#include "stream.h"
#include <R_ext/Rdynload.h>
#include <R_ext/Visibility.h>
#include <string.h>
#include <stdint.h>

enum { PREFIX = 4096 };

typedef struct {
    void *data;
    Emit emit;
    SEXP holder; // Metadata buffer, vector buffer, optional cache scratch.
    unsigned char *buffer[2];
    int pos, large;
    Reuse *reuse;
    Chunker *chunks;
    R_xlen_t emitted;
    unsigned char prefix[PREFIX];
} Writer;

// Keep the fixed pieces used by the session cache independent of the
// physical block layout. Only reconstructed XDR bytes enter the chunker.
static void frame(Writer *s, const unsigned char *p, int n, int large, Leaf *hit, int at) {
    if (s->chunks) rd_append(s->chunks, p, n, large, hit);
    else if (hit) s->emit(s->data, NULL, n, STRING_ELT(VECTOR_ELT(hit->entry, 1), at));
    else s->emit(s->data, p, n, R_NilValue);
    s->emitted++;
}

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
    frame(s, s->buffer[0], LARGE, 0, NULL, 0);
    s->pos -= LARGE;
    memcpy(s->buffer[0], s->buffer[0] + LARGE, s->pos);
}

static void flush_block(Writer *s) {
    if (!s->pos) return;
    if (!s->large && s->pos > LARGE) flush_prefix(s);
    if (s->large && s->reuse && s->reuse->capture) {
        Leaf *leaf = s->reuse->capture;
        R_xlen_t at = s->emitted - leaf->start;
        if (at < 0 || at >= XLENGTH(leaf->parts) || s->pos % leaf->width)
            Rf_error("Unexpected array block boundary");
        // Freeze exactly the bytes being published. Do not reread an R
        // object later, when a reference-based update may have changed it.
        SEXP part = stage_part(s, leaf, (int)at, s->pos);
        xdr_doubles(RAW(part), s->buffer[1], s->pos);
        share_part(s, leaf, (int)at);
    }
    frame(s, s->buffer[s->large], s->pos, s->large, NULL, 0);
    s->pos = 0;
    R_CheckUserInterrupt();
}

// Raw bytes and 32-bit words arrive from R in sub-32 KiB writes.
// They share the metadata stream, whose boundaries can split a word.
static void small_bytes(unsigned char *dst, const unsigned char *src, int n, int width) {
#ifdef WORDS_BIGENDIAN
    (void)width;
    memcpy(dst, src, n);
#else
    if (width == 1) {
        memcpy(dst, src, n);
        return;
    }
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

static void small_layout(Writer *s, Leaf *leaf, int header) {
    int pos = s->pos + header;
    leaf->head = (LARGE - pos % LARGE) % LARGE;
    leaf->start = s->emitted + (pos + leaf->head) / LARGE;
    int rest = leaf->bytes - leaf->head;
    leaf->tail = rest % LARGE;
    leaf->body = rest - leaf->tail;
}

// Copy the exact bytes R emitted. Round each interior block out to whole
// words. Unaligned neighbors overlap by one word in the cache only.
static void capture_small(Writer *s, Leaf *leaf, const unsigned char *p, int n) {
    int width = leaf->width;
    int pos = leaf->seen;
    if (n >= LARGE || n % width || n > leaf->bytes - pos) {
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
    int base = leaf->head - leaf->head % width;
    int span = LARGE + (leaf->head % width ? width : 0);
    int k = pos > base ? (pos - base - 1) / LARGE : 0;
    for (; k < leaf->body / LARGE; k++) {
        int start = base + k * LARGE;
        if (start >= pos + n) break;
        int lo = pos > start ? pos : start;
        int hi = pos + n < start + span ? pos + n : start + span;
        if (lo >= hi) continue;
        SEXP part = stage_part(s, leaf, k, span);
        small_bytes(RAW(part) + (lo - start), p + (lo - pos), hi - lo, width);
        if (hi == start + span) share_part(s, leaf, k);
    }
    if (leaf->seen == leaf->bytes) s->reuse->capture = NULL;
}

static void emit_small(Writer *s, Leaf *leaf) {
    SEXP parts = VECTOR_ELT(leaf->entry, 0);
    int previous = leaf->head;
    // Content boundaries are chosen downstream. Keep the old comparison
    // alignment even when preceding metadata grew or shrank.
    if (s->chunks) flush_block(s);
    else small_layout(s, leaf, 0);
    int width = leaf->width;
    const unsigned char *src = rd_data(leaf);
    unsigned char *buf = s->buffer[0];
    // Finish the preceding metadata block. Up to three extra XDR bytes
    // fit in the marker slack and are never published here.
    if (s->pos >= LARGE) flush_prefix(s);
    if (leaf->head) {
        int n = (leaf->head + width - 1) & ~(width - 1);
        small_bytes(buf + s->pos, src, n, width);
        s->pos += leaf->head;
        flush_block(s);
    }
    int skip = leaf->head % width;
    int span = LARGE + (skip ? width : 0);
    for (int k = 0; k < leaf->body / LARGE; k++) {
        const unsigned char *now = src + (leaf->head - skip) + k * LARGE;
        SEXP part = previous == leaf->head ? VECTOR_ELT(parts, k) : R_NilValue;
        if (part != R_NilValue && !memcmp(RAW(part), now, span)) {
            SET_VECTOR_ELT(leaf->parts, k, part);
            frame(s, NULL, LARGE, 0, leaf, k);
        } else {
            // Fixed boundaries may shift after an edit to the prefix.
            part = k ? VECTOR_ELT(leaf->parts, k - 1) : R_NilValue;
            if (!k || memcmp(RAW(part), now, span)) {
                part = Rf_allocVector(RAWSXP, span);
                memcpy(RAW(part), now, span);
            }
            SET_VECTOR_ELT(leaf->parts, k, part);
            small_bytes(buf, RAW(part), span, width);
            frame(s, buf + skip, LARGE, 0, NULL, 0);
        }
        R_CheckUserInterrupt();
    }
    if (leaf->tail) {
        small_bytes(buf, src + (leaf->head - skip) + leaf->body, leaf->tail + skip, width);
        if (skip) memmove(buf, buf + skip, leaf->tail);
        s->pos = leaf->tail;
    }
}

static void emit_large(Writer *s, Leaf *leaf) {
    SEXP old = VECTOR_ELT(leaf->entry, 0);
    leaf->start = s->emitted;
    const unsigned char *src = rd_data(leaf);
    for (int k = 0; k < LENGTH(old); k++) {
        int offset = k * BLOCK;
        SEXP part = VECTOR_ELT(old, k);
        int n = LENGTH(part);
        const unsigned char *now = src + offset;
        if (!memcmp(RAW(part), now, n)) {
            SET_VECTOR_ELT(leaf->parts, k, part);
            frame(s, NULL, n, 1, leaf, k);
        } else {
            // Emit copies the bytes before returning. Convert that private
            // buffer back in place so a sparse edit needs no second MiB.
            SEXP copy = stage_part(s, leaf, k, n);
            xdr_doubles(RAW(copy), now, n);
            frame(s, RAW(copy), n, 1, NULL, 0);
            xdr_doubles(RAW(copy), RAW(copy), n);
            share_part(s, leaf, k);
        }
        R_CheckUserInterrupt();
    }
}

// The leading partial block can include unrelated metadata. After a
// change, first advances past every block that includes changed bytes.
typedef struct {
    Leaf *hit;
    R_xlen_t start, first;
} StringKeys;

static void string_block(Writer *s, const StringKeys *keys,
                         const unsigned char *data, int n, int large) {
    R_xlen_t at = s->emitted - keys->start;
    Leaf *hit = keys->hit;
    if (s->emitted < keys->first || at < 0 ||
        (hit && !s->chunks && at >= XLENGTH(VECTOR_ELT(hit->entry, 1)))) hit = NULL;
    frame(s, data, n, large, hit, (int)at);
    R_CheckUserInterrupt();
}

// Short writes share the existing metadata buffer, including any partial
// block from the preceding group. Only whole interior blocks bypass it.
static void string_bytes(Writer *s, const StringKeys *keys,
                         const unsigned char *p, int n) {
    while (n) {
        if (!s->pos && n >= LARGE) {
            string_block(s, keys, p, LARGE, 0);
            p += LARGE;
            n -= LARGE;
        } else {
            int k = n < LARGE - s->pos ? n : LARGE - s->pos;
            memcpy(s->buffer[0] + s->pos, p, k);
            s->pos += k;
            p += k;
            n -= k;
            if (s->pos == LARGE) {
                string_block(s, keys, s->buffer[0], LARGE, 0);
                s->pos = 0;
            }
        }
    }
}

// Each long CHARSXP is a separate large run: even the next string must
// begin with short header writes. Use its immutable bytes directly.
static void long_string(Writer *s, const StringKeys *keys, SEXP string) {
    if (s->pos) {
        string_block(s, keys, s->buffer[0], s->pos, 0);
        s->pos = 0;
    }
    const unsigned char *p = (const unsigned char *)CHAR(string);
    int n = LENGTH(string);
    while (n) {
        int k = n < BLOCK ? n : BLOCK;
        string_block(s, keys, p, k, 1);
        p += k;
        n -= k;
    }
}

static void emit_strings(Writer *s, Leaf *leaf) {
    if (s->pos >= LARGE) flush_prefix(s);
    leaf->head = s->pos;
    leaf->start = s->emitted + (s->pos != 0);
    StringKeys keys = {.start = leaf->start, .first = leaf->start};
    SEXP entry = leaf->entry;
    SEXP old = R_NilValue;
    if (entry != R_NilValue &&
        (s->chunks || INTEGER_ELT(VECTOR_ELT(entry, 3), 0) == leaf->head))
        old = VECTOR_ELT(entry, 0);
    for (int i = 0; i < LENGTH(leaf->parts); i++) {
        SEXP group = VECTOR_ELT(leaf->parts, i);
        SEXP bytes = VECTOR_ELT(group, 1);
        SEXP spans = VECTOR_ELT(group, 2);
        keys.hit = NULL;
        if (old != R_NilValue && i < LENGTH(old)) {
            SEXP prev = VECTOR_ELT(old, i);
            if (prev == group) keys.hit = leaf;
            else if (s->chunks) {
                // Translate the next unchanged group's byte positions back
                // to the prior payload. The chunker checks the boundary too.
                leaf->cuts.shift += rd_group_bytes(prev) - rd_group_bytes(group);
            } else if (LENGTH(VECTOR_ELT(prev, 1)) != LENGTH(bytes) ||
                       VECTOR_ELT(prev, 2) != R_NilValue || spans != R_NilValue)
                old = R_NilValue;
        }
        int offset = 0;
        if (spans != R_NilValue) {
            SEXP strings = VECTOR_ELT(group, 0);
            for (int j = 0; j < LENGTH(spans); j += 2) {
                int start = INTEGER_ELT(spans, j);
                SEXP string = STRING_ELT(strings, INTEGER_ELT(spans, j + 1));
                string_bytes(s, &keys, RAW(bytes) + offset, start - offset);
                long_string(s, &keys, string);
                offset = start;
            }
        }
        string_bytes(s, &keys, RAW(bytes) + offset, LENGTH(bytes) - offset);
        // Even an equal-length edit dirties a block that straddles groups.
        if (!keys.hit) keys.first = s->emitted + (s->pos != 0);
    }
    leaf->string_keys = (int)(s->emitted - leaf->start);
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
        if (s->chunks) {
            int wrapped = TYPEOF(leaf->value) != STRSXP && leaf->entry == R_NilValue;
            leaf->cuts.begin = s->chunks->total + s->pos - (wrapped ? 8 : 0);
        }
        if (TYPEOF(leaf->value) == STRSXP) {
            if (memcmp(end - 5, pair + 11, 5)) Rf_error("Unexpected character marker");
            end[-5] = STRSXP;
            int len = LENGTH(leaf->value);
            small_bytes(end - 4, (const unsigned char *)&len, 4, 4);
            memcpy(leaf->header, end - 8, 8);
            emit_strings(s, leaf);
        } else if (leaf->entry == R_NilValue) {
            // Remove the wrapper before the real vector header arrives.
            if (s->pos < 16 || memcmp(end - 16, pair, 16))
                Rf_error("Unexpected list header. Disable rdstore.reuse");
            s->pos -= 16;
            if (rd_unit(leaf) == LARGE) {
                small_layout(s, leaf, 8);
                leaf->seen = -8;
            }
            r->capture = leaf;
        } else {
            if (memcmp(end - 8, leaf->header, 3) || memcmp(end - 5, pair + 11, 5))
                Rf_error("Unexpected marker header. Disable rdstore.reuse");
            memcpy(end - 8, leaf->header, 8);
            if (rd_unit(leaf) == LARGE) {
                emit_small(s, leaf);
                return;
            }
            flush_block(s);
            emit_large(s, leaf);
            // Re-encode the short suffix with the following metadata.
            if (leaf->tail) {
                xdr_doubles(s->buffer[0], rd_data(leaf) + leaf->body, leaf->tail);
                s->pos = leaf->tail;
            }
        }
        return;
    }
    if (r && r->capture && rd_unit(r->capture) == LARGE)
        capture_small(s, r->capture, p, n);
    // Version 1 aligns long vector runs independently of preceding metadata.
    int large = n >= LARGE;
    if (large != s->large) {
        Leaf *leaf = r ? r->capture : NULL;
        if (leaf && large) {
            if (s->pos < 8) Rf_error("Missing vector header");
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
    // Grow only when the prefix is full. This is a storage boundary,
    // never a frame boundary, even if one write crosses it.
    if (!s->buffer[large] ||
        (s->buffer[large] == s->prefix && n > PREFIX - s->pos)) {
        SEXP buf = PROTECT(Rf_allocVector(RAWSXP, capacity + slack));
        if (s->pos) memcpy(RAW(buf), s->buffer[large], s->pos);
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

void rd_serialize(SEXP x, void *data, Emit emit, Reuse *reuse, int content) {
    Chunker chunks = {.emit = emit, .data = data, .reuse = reuse,
                      .holder = PROTECT(content ? Rf_allocVector(VECSXP, 1) : R_NilValue)};
    Writer s = {.reuse = reuse, .data = data, .emit = emit, .chunks = content ? &chunks : NULL,
                .holder = PROTECT(Rf_allocVector(VECSXP, reuse ? 3 : 2))};
    // Cache markers need the full metadata buffer and its extra slack.
    if (!reuse) s.buffer[0] = s.prefix;
    struct R_outpstream_st out;
    R_InitOutPStream(&out, &s, R_pstream_xdr_format, 3, put_char, put_bytes,
                     NULL, R_NilValue);
    R_Serialize(x, &out);
    if (reuse && reuse->next != reuse->count)
        Rf_error("Missing serialization marker");
    // A single partial frame has no boundary to choose. Send it straight
    // to the codec without allocating a second 32 KiB window.
    if (!reuse && !s.emitted) s.chunks = NULL;
    flush_block(&s);
    if (s.chunks) rd_finish(s.chunks);
    UNPROTECT(2);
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

static SEXP stream_write(SEXP x, SEXP dest, SEXP threads, SEXP cache, SEXP mode) {
    int content = Rf_asLogical(mode) == TRUE;
#ifdef RDSTORE_NATIVE
    if (TYPEOF(dest) == STRSXP) return rd_process(x, R_NilValue, dest, threads, cache, content, 0);
#endif
    if (!Rf_isFunction(dest)) Rf_error("Invalid block writer");
    rd_serialize(x, dest, emit_r, NULL, content);
    return R_NilValue;
}

static SEXP rust_write(SEXP x, SEXP dest, SEXP threads, SEXP cache, SEXP mode) {
#ifdef RDSTORE_RUST
    return rd_process(x, R_NilValue, dest, threads, cache, Rf_asLogical(mode) == TRUE, 1);
#else
    Rf_error("Rust writer is unavailable. Reinstall rdstore with --configure-args=--enable-rust");
#endif
}

static SEXP stream_read(SEXP src, SEXP ids, SEXP threads) {
#ifdef RDSTORE_NATIVE
    if (TYPEOF(src) == STRSXP && TYPEOF(ids) == STRSXP)
        return rd_process(R_NilValue, ids, src, threads, R_NilValue, 0, 0);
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

static SEXP rust_available(void) {
#ifdef RDSTORE_RUST
    return Rf_ScalarLogical(rd_rust_ready());
#else
    return Rf_ScalarLogical(FALSE);
#endif
}

static const R_CallMethodDef calls[] = {
    {"index_bytes", (DL_FUNC)&index_bytes, 1},
    {"valid_snapshot_id", (DL_FUNC)&valid_snapshot_id, 1},
    {"valid_block_ids", (DL_FUNC)&valid_block_ids, 1},
    {"publish_file", (DL_FUNC)&publish_file, 3},
    {"stream_write", (DL_FUNC)&stream_write, 5},
    {"rust_write", (DL_FUNC)&rust_write, 5},
    {"stream_read", (DL_FUNC)&stream_read, 3},
    {"rust_read", (DL_FUNC)&rust_read, 3},
    {"rust_setup", (DL_FUNC)&rust_setup, 2},
    {"rust_available", (DL_FUNC)&rust_available, 0},
    {"native_available", (DL_FUNC)&native_available, 0},
    {NULL, NULL, 0}
};
void attribute_visible R_init_rdstore(DllInfo *dll) {
    R_registerRoutines(dll, NULL, calls, NULL, NULL);
    R_useDynamicSymbols(dll, FALSE);
    R_forceSymbols(dll, TRUE);
}
