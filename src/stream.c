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
    if (dst != src) memcpy(dst, src, n);
#else
    for (int i = 0; i < n; i += 8) {
#if defined(__GNUC__) || defined(__clang__)
        uint64_t word;
        memcpy(&word, src + i, 8);
        word = __builtin_bswap64(word);
        memcpy(dst + i, &word, 8);
#else
        unsigned char word[8];
        memcpy(word, src + i, 8);
        for (int j = 0; j < 8; j++) dst[i + j] = word[7 - j];
#endif
    }
#endif
}

// Only newly staged storage may be written. Repeated blocks share the
// preceding immutable copy and leave one spare buffer for the next block.
static SEXP stage_part(Writer *s, Leaf *leaf, int at, int n) {
    SEXP part = VECTOR_ELT(leaf->parts, at);
    if (part != R_NilValue) return part;
    part = VECTOR_ELT(s->holder, 2);
    if (part == R_NilValue || LENGTH(part) != n) part = Rf_allocVector(RAWSXP, n);
    SET_VECTOR_ELT(leaf->parts, at, part);
    SET_VECTOR_ELT(s->holder, 2, R_NilValue);
    return part;
}

static void share_part(Writer *s, Leaf *leaf, int at) {
    if (!at) return;
    SEXP part = VECTOR_ELT(leaf->parts, at);
    SEXP prev = VECTOR_ELT(leaf->parts, at - 1);
    if (LENGTH(prev) == LENGTH(part) && !memcmp(RAW(prev), RAW(part), LENGTH(part))) {
        SET_VECTOR_ELT(s->holder, 2, part);
        SET_VECTOR_ELT(leaf->parts, at, prev);
    }
}

static void flush_prefix(Writer *s) {
    s->emit(s->data, s->buffer[0], LARGE, R_NilValue);
    s->emitted++;
    s->pos -= LARGE;
    memcpy(s->buffer[0], s->buffer[0] + LARGE, s->pos);
}

static void flush_block(Writer *s) {
    if (!s->pos) return;
    if (!s->large && s->pos > LARGE) flush_prefix(s);
    if (s->large && s->reuse && s->reuse->capture) {
        Leaf *leaf = s->reuse->capture;
        R_xlen_t at = s->emitted - leaf->start;
        if (at < 0 || at >= XLENGTH(leaf->parts) || s->pos % 8)
            Rf_error("Unexpected array block boundary");
        // Freeze exactly the bytes being published. Do not reread an R
        // object later, when a reference-based update may have changed it.
        SEXP part = stage_part(s, leaf, (int)at, s->pos);
        xdr_doubles(RAW(part), s->buffer[1], s->pos);
        share_part(s, leaf, (int)at);
    }
    s->emit(s->data, s->buffer[s->large], s->pos, R_NilValue);
    s->emitted++;
    s->pos = 0;
    R_CheckUserInterrupt();
}

// Integer vectors currently arrive from R in sub-32 KiB XDR writes.
// They share the metadata stream, whose boundaries can split a word.
static void xdr_ints(unsigned char *dst, const unsigned char *src, int n) {
#ifdef WORDS_BIGENDIAN
    memcpy(dst, src, n);
#else
    for (int i = 0; i < n; i += 4) {
#if defined(__GNUC__) || defined(__clang__)
        uint32_t word;
        memcpy(&word, src + i, 4);
        word = __builtin_bswap32(word);
        memcpy(dst + i, &word, 4);
#else
        for (int j = 0; j < 4; j++) dst[i + j] = src[i + 3 - j];
#endif
    }
#endif
}

static void integer_layout(Writer *s, Leaf *leaf, int header) {
    int pos = s->pos + header;
    leaf->head = (LARGE - pos % LARGE) % LARGE;
    leaf->start = s->emitted + (pos + leaf->head) / LARGE;
    int rest = leaf->bytes - leaf->head;
    leaf->tail = rest % LARGE;
    leaf->body = rest - leaf->tail;
}

// Copy the exact bytes R emitted. Round each interior block out to whole
// integers. Unaligned neighbors overlap by one word in the cache only.
static void capture_integers(Writer *s, Leaf *leaf, const unsigned char *p, int n) {
    int pos = leaf->seen;
    if (n >= LARGE || n % 4 || n > leaf->bytes - pos) {
        // A different serializer layout is valid v1, but cannot use this cache.
        leaf->body = 0;
        s->reuse->capture = NULL;
        return;
    }
    leaf->seen += n;
    if (pos < 0) {
        int take = n < -pos ? n : -pos;
        memcpy(leaf->header + (8 + pos), p, take);
        pos += take;
        p += take;
        n -= take;
    }
    if (!n) return;
    int base = leaf->head - leaf->head % 4;
    int span = LARGE + (leaf->head % 4 ? 4 : 0);
    int k = pos > base ? (pos - base - 1) / LARGE : 0;
    for (; k < leaf->body / LARGE; k++) {
        int start = base + k * LARGE;
        if (start >= pos + n) break;
        int lo = pos > start ? pos : start;
        int hi = pos + n < start + span ? pos + n : start + span;
        if (lo >= hi) continue;
        SEXP part = stage_part(s, leaf, k, span);
        xdr_ints(RAW(part) + (lo - start), p + (lo - pos), hi - lo);
        if (hi == start + span) share_part(s, leaf, k);
    }
    if (leaf->seen == leaf->bytes) s->reuse->capture = NULL;
}

static void emit_integers(Writer *s, Leaf *leaf) {
    SEXP parts = VECTOR_ELT(leaf->entry, 0);
    SEXP keys = VECTOR_ELT(leaf->entry, 1);
    int previous = leaf->head;
    integer_layout(s, leaf, 0);
    const unsigned char *src = (const unsigned char *)INTEGER_RO(leaf->value);
    unsigned char *buf = s->buffer[0];
    // Finish the preceding metadata block. Up to three extra XDR bytes
    // fit in the marker slack and are never published here.
    if (s->pos >= LARGE) flush_prefix(s);
    if (leaf->head) {
        xdr_ints(buf + s->pos, src, (leaf->head + 3) & ~3);
        s->pos = LARGE;
        flush_block(s);
    }
    int skip = leaf->head % 4;
    int span = LARGE + (skip ? 4 : 0);
    for (int k = 0; k < leaf->body / LARGE; k++) {
        const unsigned char *now = src + (leaf->head - skip) + k * LARGE;
        SEXP part = previous == leaf->head ? VECTOR_ELT(parts, k) : R_NilValue;
        if (part != R_NilValue && !memcmp(RAW(part), now, span)) {
            SET_VECTOR_ELT(leaf->parts, k, part);
            s->emit(s->data, NULL, LARGE, STRING_ELT(keys, k));
        } else {
            // A different prefix shifts all v1 boundaries. Re-encode from
            // the current values and learn the new layout in this pass.
            part = k ? VECTOR_ELT(leaf->parts, k - 1) : R_NilValue;
            if (!k || memcmp(RAW(part), now, span)) {
                part = Rf_allocVector(RAWSXP, span);
                memcpy(RAW(part), now, span);
            }
            SET_VECTOR_ELT(leaf->parts, k, part);
            xdr_ints(buf, RAW(part), span);
            s->emit(s->data, buf + skip, LARGE, R_NilValue);
        }
        s->emitted++;
        R_CheckUserInterrupt();
    }
    if (leaf->tail) {
        xdr_ints(buf, src + (leaf->head - skip) + leaf->body, leaf->tail + skip);
        if (skip) memmove(buf, buf + skip, leaf->tail);
        s->pos = leaf->tail;
    }
}

static void emit_doubles(Writer *s, Leaf *leaf) {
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
            // Emit copies the bytes before returning. Convert that private
            // buffer back in place so a sparse edit needs no second MiB.
            SEXP copy = stage_part(s, leaf, k, n);
            xdr_doubles(RAW(copy), now, n);
            s->emit(s->data, RAW(copy), n, R_NilValue);
            xdr_doubles(RAW(copy), RAW(copy), n);
            share_part(s, leaf, k);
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
            if (TYPEOF(leaf->value) == INTSXP) {
                integer_layout(s, leaf, 8);
                leaf->seen = -8;
            }
            r->capture = leaf;
        } else {
            if (memcmp(end - 8, leaf->header, 3) || memcmp(end - 5, pair + 11, 5))
                Rf_error("Unexpected marker header. Disable rdstore.reuse");
            memcpy(end - 8, leaf->header, 8);
            if (TYPEOF(leaf->value) == INTSXP) {
                emit_integers(s, leaf);
                return;
            }
            flush_block(s);
            emit_doubles(s, leaf);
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
    if (r && r->capture && TYPEOF(r->capture->value) == INTSXP)
        capture_integers(s, r->capture, p, n);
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
