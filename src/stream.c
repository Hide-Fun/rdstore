#define R_NO_REMAP
#include <R.h>
#include <Rinternals.h>
#include <R_ext/Rdynload.h>
#include <R_ext/Visibility.h>
#include <string.h>

enum { BLOCK = 1048576, LARGE = 32768 };
typedef struct {
    SEXP holder, callback;
    int pos, large;
} State;

static void flush_block(State *s) {
    if (!s->pos) return;
    SEXP buf = VECTOR_ELT(s->holder, 0);
    if (s->pos < LENGTH(buf)) {
        SEXP tail = PROTECT(Rf_allocVector(RAWSXP, s->pos));
        memcpy(RAW(tail), RAW(buf), s->pos);
        SET_VECTOR_ELT(s->holder, 0, tail);
        UNPROTECT(1);
    }
    SEXP call = PROTECT(Rf_lang2(s->callback, VECTOR_ELT(s->holder, 0)));
    Rf_eval(call, R_GlobalEnv);
    UNPROTECT(1);
    s->pos = 0;
    SET_VECTOR_ELT(s->holder, 0, R_NilValue);
    R_CheckUserInterrupt();
}

static void put_bytes(R_outpstream_t out, void *src, int n) {
    State *s = out->data;
    unsigned char *p = src;
    // Align long vector runs independently of preceding metadata length.
    if ((n >= LARGE) != s->large) flush_block(s);
    s->large = n >= LARGE;
    while (n > 0) {
        if (!s->pos) {
            SEXP buf = PROTECT(Rf_allocVector(RAWSXP, s->large ? BLOCK : LARGE));
            SET_VECTOR_ELT(s->holder, 0, buf);
            UNPROTECT(1);
        }
        int capacity = LENGTH(VECTOR_ELT(s->holder, 0));
        int k = n < capacity - s->pos ? n : capacity - s->pos;
        memcpy(RAW(VECTOR_ELT(s->holder, 0)) + s->pos, p, k);
        p += k; n -= k; s->pos += k;
        if (s->pos == capacity) flush_block(s);
    }
}
static void put_char(R_outpstream_t out, int c) {
    unsigned char b = c;
    put_bytes(out, &b, 1);
}
static SEXP stream_write(SEXP x, SEXP callback) {
    State s = {PROTECT(Rf_allocVector(VECSXP, 1)), callback, 0, 0};
    struct R_outpstream_st out;
    R_InitOutPStream(&out, &s, R_pstream_xdr_format, 3, put_char, put_bytes, NULL, R_NilValue);
    R_Serialize(x, &out);
    flush_block(&s);
    UNPROTECT(1);
    return R_NilValue;
}

static void get_bytes(R_inpstream_t in, void *dst, int n) {
    State *s = in->data;
    unsigned char *p = dst;
    while (n > 0) {
        SEXP buf = VECTOR_ELT(s->holder, 0);
        if (buf == R_NilValue || s->pos == XLENGTH(buf)) {
            SEXP call = PROTECT(Rf_lang1(s->callback));
            buf = PROTECT(Rf_eval(call, R_GlobalEnv));
            if (TYPEOF(buf) != RAWSXP || !XLENGTH(buf) || XLENGTH(buf) > BLOCK)
                Rf_error("Invalid block");
            SET_VECTOR_ELT(s->holder, 0, buf);
            UNPROTECT(2);
            s->pos = 0;
        }
        int k = LENGTH(buf) - s->pos;
        if (k > n) k = n;
        memcpy(p, RAW(buf) + s->pos, k);
        p += k; n -= k; s->pos += k;
    }
}
static int get_char(R_inpstream_t in) {
    unsigned char b;
    get_bytes(in, &b, 1);
    return b;
}
static SEXP stream_read(SEXP callback) {
    State s = {PROTECT(Rf_allocVector(VECSXP, 1)), callback, 0, 0};
    struct R_inpstream_st in;
    R_InitInPStream(&in, &s, R_pstream_any_format, get_char, get_bytes, NULL, R_NilValue);
    SEXP x = PROTECT(R_Unserialize(&in));
    if (s.pos != XLENGTH(VECTOR_ELT(s.holder, 0))) Rf_error("Trailing bytes");
    UNPROTECT(2);
    return x;
}
static const R_CallMethodDef calls[] = {
    {"stream_write", (DL_FUNC)&stream_write, 2},
    {"stream_read", (DL_FUNC)&stream_read, 1},
    {NULL, NULL, 0}
};
void attribute_visible R_init_rdstore(DllInfo *dll) {
    R_registerRoutines(dll, NULL, calls, NULL, NULL);
    R_useDynamicSymbols(dll, FALSE);
    R_forceSymbols(dll, TRUE);
}
