#include "stream.h"
#include <R_ext/Rdynload.h>
#include <R_ext/Visibility.h>
#include <string.h>
#include <stdint.h>

typedef struct {
    void *data;
    Emit emit;
    SEXP holder; // Metadata buffer, vector buffer, optional cache scratch.
    unsigned char *buffer[2];
    int pos, large;
    Reuse *reuse;
    R_xlen_t emitted;
} Writer;

// XDR stores binary64 in big-endian order. Work on bytes to preserve
// NA/NaN payloads and signed zeros, including at unaligned block boundaries.
static void xdr_doubles(unsigned char *dst, const unsigned char *src, int n) {
#ifdef WORDS_BIGENDIAN
    memcpy(dst, src, n);
#else
    for (int i = 0; i < n; i += 8) {
#if defined(__GNUC__) || defined(__clang__)
        uint64_t word;
        memcpy(&word, src + i, 8);
        word = __builtin_bswap64(word);
        memcpy(dst + i, &word, 8);
#else
        for (int j = 0; j < 8; j++) dst[i + j] = src[i + 7 - j];
#endif
    }
#endif
}

static void flush_block(Writer *s) {
    if (!s->pos) return;
    if (!s->large && s->pos > LARGE) {
        s->emit(s->data, s->buffer[0], LARGE, R_NilValue);
        s->emitted++;
        s->pos -= LARGE;
        memcpy(s->buffer[0], s->buffer[0] + LARGE, s->pos);
    }
    if (s->large && s->reuse && s->reuse->capture) {
        Leaf *leaf = s->reuse->capture;
        R_xlen_t at = s->emitted - leaf->start;
        if (at < 0 || at >= XLENGTH(leaf->parts) || s->pos % 8)
            Rf_error("Unexpected array block boundary");
        // Freeze exactly the bytes being published. Do not reread an R
        // object later, when a reference-based update may have changed it.
        SEXP copy = VECTOR_ELT(s->holder, 2);
        if (copy == R_NilValue || LENGTH(copy) != s->pos) {
            copy = PROTECT(Rf_allocVector(RAWSXP, s->pos));
            SET_VECTOR_ELT(s->holder, 2, copy);
            UNPROTECT(1);
        }
        xdr_doubles(RAW(copy), s->buffer[1], s->pos);
        SEXP prev = at ? VECTOR_ELT(leaf->parts, at - 1) : R_NilValue;
        if (at && LENGTH(prev) == s->pos && !memcmp(RAW(prev), RAW(copy), s->pos)) {
            // Keep a single scratch allocation for long runs of equal blocks.
            SET_VECTOR_ELT(leaf->parts, at, prev);
        } else {
            SET_VECTOR_ELT(leaf->parts, at, copy);
            SET_VECTOR_ELT(s->holder, 2, R_NilValue);
        }
    }
    s->emit(s->data, s->buffer[s->large], s->pos, R_NilValue);
    s->emitted++;
    s->pos = 0;
    R_CheckUserInterrupt();
}

static void emit_array(Writer *s, Leaf *leaf) {
    SEXP old = VECTOR_ELT(leaf->entry, 0);
    SEXP keys = VECTOR_ELT(leaf->entry, 1);
    leaf->start = s->emitted;
    for (int k = 0; k < LENGTH(keys); k++) {
        int offset = k * BLOCK;
        SEXP part = VECTOR_ELT(old, k);
        int n = LENGTH(part);
        const unsigned char *now = (const unsigned char *)rd_at(leaf->value, offset / 8);
        if (!memcmp(RAW(part), now, n)) {
            SET_VECTOR_ELT(leaf->parts, k, part);
            s->emit(s->data, NULL, n, STRING_ELT(keys, k));
        } else {
            SEXP copy = k ? VECTOR_ELT(leaf->parts, k - 1) : R_NilValue;
            if (!k || LENGTH(copy) != n || memcmp(RAW(copy), now, n)) {
                copy = PROTECT(Rf_allocVector(RAWSXP, n));
                memcpy(RAW(copy), now, n);
                SET_VECTOR_ELT(leaf->parts, k, copy);
                UNPROTECT(1);
            } else {
                SET_VECTOR_ELT(leaf->parts, k, copy);
            }
            if (!s->buffer[1]) {
                SEXP buf = PROTECT(Rf_allocVector(RAWSXP, BLOCK));
                SET_VECTOR_ELT(s->holder, 1, buf);
                s->buffer[1] = RAW(buf);
                UNPROTECT(1);
            }
            xdr_doubles(s->buffer[1], RAW(copy), n);
            s->emit(s->data, s->buffer[1], n, R_NilValue);
        }
        s->emitted++;
        R_CheckUserInterrupt();
    }
}

static void put_bytes(R_outpstream_t out, void *src, int n) {
    Writer *s = out->data;
    const unsigned char *p = src;
    Reuse *r = s->reuse;
    if (r && n == 1 && r->next < r->count &&
        src == RAW(r->leaves[r->next].marker)) {
        Leaf *leaf = &r->leaves[r->next++];
        static const unsigned char pair[] = {0, 0, 0, VECSXP, 0, 0, 0, 2,
                                             0, 0, 0, RAWSXP, 0, 0, 0, 1};
        if (s->large || s->pos < 8) Rf_error("Unexpected serialization marker");
        unsigned char *end = s->buffer[0] + s->pos;
        if (leaf->entry == R_NilValue) {
            // Remove the wrapper before the real vector header arrives.
            if (s->pos < 16 || memcmp(end - 16, pair, 16))
                Rf_error("Unexpected list header. Disable rdstore.reuse");
            s->pos -= 16;
            r->capture = leaf;
        } else {
            if (memcmp(end - 8, leaf->header, 3) || memcmp(end - 5, pair + 11, 5))
                Rf_error("Unexpected marker header. Disable rdstore.reuse");
            memcpy(end - 8, leaf->header, 8);
            flush_block(s);
            emit_array(s, leaf);
            // Rebuild the unaligned suffix directly in the metadata buffer.
            // It may straddle two storage chunks in an experimental matrix.
            for (int pos = leaf->body; pos < leaf->bytes;) {
                int take = BLOCK - pos % BLOCK;
                if (take > leaf->bytes - pos) take = leaf->bytes - pos;
                const double *src = rd_at(leaf->value, pos / 8);
                xdr_doubles(s->buffer[0] + s->pos, (const unsigned char *)src, take);
                s->pos += take;
                pos += take;
            }
        }
        return;
    }
    // Version 1 aligns long vector runs independently of preceding metadata.
    int large = n >= LARGE;
    if (large != s->large) {
        Leaf *leaf = r ? r->capture : NULL;
        if (leaf && large) {
            if (s->pos < 8) Rf_error("Missing double vector header");
            memcpy(leaf->header, s->buffer[0] + s->pos - 8, 8);
        }
        flush_block(s);
        if (leaf && large) leaf->start = s->emitted;
        if (leaf && !large) {
            if (n == leaf->bytes - leaf->body) leaf->tail = n;
            r->capture = NULL;
        }
    }
    if (large && r && r->capture) {
        Leaf *leaf = r->capture;
        if (n > leaf->bytes - leaf->body) Rf_error("Invalid array length");
        leaf->body += n;
    }
    s->large = large;
    int capacity = large ? BLOCK : LARGE;
    // Keep the last 16 bytes available even across a metadata boundary.
    int slack = !large && r ? 16 : 0;
    if (!s->buffer[large]) {
        SEXP buf = PROTECT(Rf_allocVector(RAWSXP, capacity + slack));
        SET_VECTOR_ELT(s->holder, large, buf);
        s->buffer[large] = RAW(buf);
        UNPROTECT(1);
    }
    while (n > 0) {
        int space = capacity + slack - s->pos;
        int k = n < space ? n : space;
        memcpy(s->buffer[large] + s->pos, p, k);
        p += k; n -= k; s->pos += k;
        if (s->pos == capacity + slack) {
            s->pos = capacity;
            flush_block(s);
            if (slack) memcpy(s->buffer[0], s->buffer[0] + capacity, slack);
            s->pos = slack;
        }
    }
}

static void put_char(R_outpstream_t out, int c) {
    unsigned char b = c;
    put_bytes(out, &b, 1);
}

void rd_serialize(SEXP x, void *data, Emit emit, Reuse *reuse) {
    Writer s = {.reuse = reuse, .data = data, .emit = emit,
                .holder = PROTECT(Rf_allocVector(VECSXP, reuse ? 3 : 2))};
    struct R_outpstream_st out;
    R_InitOutPStream(&out, &s, R_pstream_xdr_format, 3, put_char, put_bytes,
                     rd_guard, R_NilValue);
    R_Serialize(x, &out);
    if (reuse && reuse->next != reuse->count)
        Rf_error("Missing serialization marker");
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
static void emit_r(void *data, const unsigned char *bytes, int n, SEXP key) {
    (void)key;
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

static SEXP stream_write(SEXP x, SEXP dest, SEXP threads, SEXP cache) {
#ifdef RDSTORE_NATIVE
    if (TYPEOF(dest) == STRSXP) return rd_process(x, R_NilValue, dest, threads, cache);
#endif
    if (!Rf_isFunction(dest)) Rf_error("Invalid block writer");
    rd_serialize(x, dest, emit_r, NULL);
    return R_NilValue;
}

static SEXP stream_read(SEXP src, SEXP ids, SEXP threads) {
#ifdef RDSTORE_NATIVE
    if (TYPEOF(src) == STRSXP && TYPEOF(ids) == STRSXP)
        return rd_process(R_NilValue, ids, src, threads, R_NilValue);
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
#ifdef RDSTORE_EXPERIMENTAL_ALTREP
    {"rd_editor_tag", (DL_FUNC)&rd_editor_tag, 0},
    {"rd_is_editor", (DL_FUNC)&rd_is_editor, 1},
    {"rd_plain", (DL_FUNC)&rd_plain, 1},
    {"rd_array", (DL_FUNC)&rd_array, 1},
    {"rd_replace", (DL_FUNC)&rd_replace, 3},
#endif
    {"stream_write", (DL_FUNC)&stream_write, 4},
    {"stream_read", (DL_FUNC)&stream_read, 3},
    {"native_available", (DL_FUNC)&native_available, 0},
    {NULL, NULL, 0}
};
void attribute_visible R_init_rdstore(DllInfo *dll) {
#ifdef RDSTORE_EXPERIMENTAL_ALTREP
    rd_array_init(dll);
#endif
    R_registerRoutines(dll, NULL, calls, NULL, NULL);
    R_useDynamicSymbols(dll, FALSE);
    R_forceSymbols(dll, TRUE);
}
