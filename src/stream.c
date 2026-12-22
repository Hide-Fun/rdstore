#include "stream.h"
#include <R_ext/Rdynload.h>
#include <R_ext/Visibility.h>
#include <string.h>

typedef struct {
    void *data;
    Emit emit;
    SEXP holder;
    unsigned char *buffer[2];
    int pos, large;
} Writer;

static void flush_block(Writer *s) {
    if (!s->pos) return;
    s->emit(s->data, s->buffer[s->large], s->pos);
    s->pos = 0;
    R_CheckUserInterrupt();
}

static void put_bytes(R_outpstream_t out, void *src, int n) {
    Writer *s = out->data;
    const unsigned char *p = src;
    // Version 1 aligns long vector runs independently of preceding metadata.
    int large = n >= LARGE;
    if (large != s->large) flush_block(s);
    s->large = large;
    int capacity = large ? BLOCK : LARGE;
    if (!s->buffer[large]) {
        SEXP buf = PROTECT(Rf_allocVector(RAWSXP, capacity));
        SET_VECTOR_ELT(s->holder, large, buf);
        s->buffer[large] = RAW(buf);
        UNPROTECT(1);
    }
    while (n > 0) {
        int k = n < capacity - s->pos ? n : capacity - s->pos;
        memcpy(s->buffer[large] + s->pos, p, k);
        p += k; n -= k; s->pos += k;
        if (s->pos == capacity) flush_block(s);
    }
}

static void put_char(R_outpstream_t out, int c) {
    unsigned char b = c;
    put_bytes(out, &b, 1);
}

void rd_serialize(SEXP x, void *data, Emit emit) {
    Writer s = {.data = data, .emit = emit, .holder = PROTECT(Rf_allocVector(VECSXP, 2))};
    struct R_outpstream_st out;
    R_InitOutPStream(&out, &s, R_pstream_xdr_format, 3, put_char, put_bytes, NULL, R_NilValue);
    R_Serialize(x, &out);
    flush_block(&s);
    UNPROTECT(1);
}

typedef struct {
    void *data;
    Fetch fetch;
    const unsigned char *bytes;
    int left;
} Reader;

static void get_bytes(R_inpstream_t in, void *dst, int n) {
    Reader *s = in->data;
    unsigned char *p = dst;
    while (n > 0) {
        if (!s->left) {
            R_CheckUserInterrupt();
            s->bytes = s->fetch(s->data, &s->left);
            if (s->left <= 0 || s->left > BLOCK) Rf_error("Invalid block");
        }
        int k = n < s->left ? n : s->left;
        memcpy(p, s->bytes, k);
        p += k; n -= k; s->bytes += k; s->left -= k;
    }
}

static int get_char(R_inpstream_t in) {
    unsigned char b;
    get_bytes(in, &b, 1);
    return b;
}

SEXP rd_unserialize(void *data, Fetch fetch) {
    Reader s = {.data = data, .fetch = fetch};
    struct R_inpstream_st in;
    R_InitInPStream(&in, &s, R_pstream_any_format, get_char, get_bytes, NULL, R_NilValue);
    SEXP x = R_Unserialize(&in);
    if (s.left) Rf_error("Trailing bytes");
    return x;
}

// The callback backend uses the same stream boundaries as the native codec.
static void emit_r(void *data, const unsigned char *bytes, int n) {
    SEXP buf = PROTECT(Rf_allocVector(RAWSXP, n));
    memcpy(RAW(buf), bytes, n);
    SEXP call = PROTECT(Rf_lang2((SEXP) data, buf));
    Rf_eval(call, R_GlobalEnv);
    UNPROTECT(2);
}

static const unsigned char *fetch_r(void *data, int *n) {
    SEXP holder = data;
    SEXP buf = PROTECT(Rf_eval(VECTOR_ELT(holder, 0), R_GlobalEnv));
    if (TYPEOF(buf) != RAWSXP || XLENGTH(buf) > BLOCK) Rf_error("Invalid block");
    SET_VECTOR_ELT(holder, 1, buf);
    UNPROTECT(1);
    *n = LENGTH(buf);
    return RAW(buf);
}

static SEXP stream_write(SEXP x, SEXP dest, SEXP threads) {
#ifdef RDSTORE_NATIVE
    if (TYPEOF(dest) == STRSXP) return rd_process(x, R_NilValue, dest, threads);
#endif
    if (!Rf_isFunction(dest)) Rf_error("Invalid block writer");
    rd_serialize(x, dest, emit_r);
    return R_NilValue;
}

static SEXP stream_read(SEXP src, SEXP ids, SEXP threads) {
#ifdef RDSTORE_NATIVE
    if (TYPEOF(src) == STRSXP && TYPEOF(ids) == STRSXP)
        return rd_process(R_NilValue, ids, src, threads);
#endif
    if (!Rf_isFunction(src)) Rf_error("Invalid block reader");
    SEXP holder = PROTECT(Rf_allocVector(VECSXP, 2));
    SEXP call = PROTECT(Rf_lang1(src));
    SET_VECTOR_ELT(holder, 0, call);
    SEXP x = rd_unserialize(holder, fetch_r);
    UNPROTECT(2);
    return x;
}

static SEXP native_available(void) {
#ifdef RDSTORE_NATIVE
    return Rf_ScalarLogical(TRUE);
#else
    return Rf_ScalarLogical(FALSE);
#endif
}

static const R_CallMethodDef calls[] = {
    {"stream_write", (DL_FUNC)&stream_write, 3},
    {"stream_read", (DL_FUNC)&stream_read, 3},
    {"native_available", (DL_FUNC)&native_available, 0},
    {NULL, NULL, 0}
};
void attribute_visible R_init_rdstore(DllInfo *dll) {
    R_registerRoutines(dll, NULL, calls, NULL, NULL);
    R_useDynamicSymbols(dll, FALSE);
    R_forceSymbols(dll, TRUE);
}
