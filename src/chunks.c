#include "stream.h"
#include <stdint.h>
#include <string.h>

// Rank overlapping byte windows in a fixed byte order. The score is used
// only for placement. The codec still addresses and verifies every block
// with BLAKE3. Leave the bytes right at a boundary out of the decision so
// edits to the last word of a sparse array do not move that boundary.
static inline uint64_t word(const unsigned char *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
#ifdef WORDS_BIGENDIAN
    v = ((v & UINT64_C(0xff00ff00ff00ff00)) >> 8) |
        ((v & UINT64_C(0x00ff00ff00ff00ff)) << 8);
    v = ((v & UINT64_C(0xffff0000ffff0000)) >> 16) |
        ((v & UINT64_C(0x0000ffff0000ffff)) << 16);
    v = (v >> 32) | (v << 32);
#endif
    return v;
}

static inline uint64_t score(const unsigned char *q) {
    uint64_t a = word(q) * UINT64_C(0x9e3779b185ebca87);
    uint64_t b = word(q + 8) * UINT64_C(0xc2b2ae3d27d4eb4f);
    uint64_t d = word(q + 16) * UINT64_C(0x165667b19e3779f9);
    uint64_t h = a ^ b ^ d ^ UINT64_C(0x85ebca77c2b2ae63);
    return (h ^ (h >> 32)) * UINT64_C(0x94d049bb133111eb);
}

// Screen eight overlapping positions at once. Independent byte lanes keep
// the same sequence eligible even when its offset changes by one byte.
// Mix low bits four bytes apart to include variation in XDR integer data.
static inline uint64_t candidates(const unsigned char *p) {
    const uint64_t ones = UINT64_C(0x0101010101010101);
    uint64_t v = word(p) ^ ((word(p + 4) & (15 * ones)) << 2) ^
                 ((word(p + 12) & (3 * ones)) << 4) ^ ((word(p + 20) & ones) << 5);
    uint64_t diff = (v ^ (37 * ones)) & (63 * ones);
    return ~(diff + 127 * ones) & (128 * ones);
}

// Choose the rightmost minimum in the second half of a full buffer.
// After an insertion, overlapping search intervals usually select the
// same bytes. Once they do, every subsequent search starts in sync.
static int boundary(const unsigned char *p, int limit) {
    int cut = 0;
    uint64_t best = UINT64_MAX;
    for (int i = limit / 2 + 1; i <= limit; i += 8) {
        const unsigned char *q = p + i - 64;
        uint64_t bits = candidates(q);
        while (bits) {
#if defined(__GNUC__) || defined(__clang__)
            int j = __builtin_ctzll(bits) / 8;
#else
            int j = 0;
            while (!(bits & (UINT64_C(128) << (8 * j)))) j++;
#endif
            uint64_t h = score(q + j);
            if (h <= best) {
                best = h;
                cut = i + j;
            }
            bits &= bits - 1;
        }
    }
    if (cut) return cut;
    // Low-entropy streams may contain no candidate. Rank all positions,
    // or just one period for a repeating word (including a run of zeros).
    int first = limit / 2 + 1;
    const unsigned char *q = p + first - 64;
    if (!memcmp(q, q + 8, limit - first + 16)) first = limit - 7;
    for (int i = first; i <= limit; i++) {
        uint64_t h = score(p + i - 64);
        if (h <= best) {
            best = h;
            cut = i;
        }
    }
    return cut;
}

// Cache offsets are relative to one payload (at most 256 MiB). The low
// bit of each end position distinguishes a scored boundary from a run end.
static void remember(Chunker *c, R_xlen_t start, int n, int full) {
    if (!c->reuse) return;
    while (c->current < c->reuse->next) {
        Leaf *leaf = &c->reuse->leaves[c->current];
        Cuts *cuts = &leaf->cuts;
        R_xlen_t pos = start - cuts->begin;
        if (pos >= leaf->bytes) {
            c->current++;
            continue;
        }
        if (pos >= 0 && pos + n <= leaf->bytes) {
            if (cuts->count >= cuts->capacity) Rf_error("Too many cached boundaries");
            if (!cuts->count) {
                cuts->first = c->blocks;
                cuts->offsets[0] = (int)pos * 2;
            }
            cuts->offsets[++cuts->count] = ((int)pos + n) * 2 + full;
        }
        break;
    }
}

// A key also certifies a boundary only if the whole search window has
// been compared. A partial final window must end at the same byte.
static SEXP reusable(Chunker *c, R_xlen_t start, int full, int *n) {
    Leaf *leaf = c->match;
    if (!leaf || start < c->known) return R_NilValue;
    R_xlen_t pos = start - leaf->cuts.begin;
    if (pos < 0 || pos + c->size > leaf->bytes) return R_NilValue;
    pos += c->shift;
    if (pos < 0) return R_NilValue;
    SEXP keys = VECTOR_ELT(leaf->entry, 1);
    const int *offsets = INTEGER_RO(VECTOR_ELT(leaf->entry, 4));
    int lo = 0, hi = LENGTH(keys);
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (offsets[mid] / 2 < pos) lo = mid + 1;
        else hi = mid;
    }
    if (lo == LENGTH(keys) || offsets[lo] / 2 != pos) return R_NilValue;
    int end = offsets[lo + 1];
    int len = end / 2 - (int)pos;
    if (full ? (!(end & 1) || len < c->size / 2 || len > c->size) : len != c->size)
        return R_NilValue;
    *n = len;
    return STRING_ELT(keys, lo);
}

static void ensure_space(Chunker *c) {
    int limit = c->large ? BLOCK : LARGE;
    if (limit <= c->capacity) return;
    SEXP buf = PROTECT(Rf_allocVector(RAWSXP, limit));
    SET_VECTOR_ELT(c->holder, 0, buf);
    c->buffer = RAW(buf);
    c->capacity = limit;
    UNPROTECT(1);
}

// A verified fixed-width frame can advance the window without converting
// its payload. If a later edit touches the window, reconstruct just its
// pending suffix from private native-order copies, including split words.
static void materialize(Chunker *c) {
    if (!c->pending) return;
    ensure_space(c);
    Leaf *leaf = c->match;
    int unit = rd_unit(leaf);
    int width = leaf->width > 8 ? 8 : leaf->width;
    R_xlen_t offset = c->total - c->pending - leaf->cuts.begin - leaf->head;
    if (offset < 0 || offset + c->pending > leaf->body)
        Rf_error("Invalid cached frame range");
    while (c->pending) {
        int pos = (int)(offset % unit);
        int take = unit - pos < c->pending ? unit - pos : c->pending;
        SEXP part = VECTOR_ELT(leaf->parts, offset / unit);
        const unsigned char *src = RAW(part);
        unsigned char *dst = c->buffer + c->size - c->pending;
        pos += leaf->head % width;
#ifdef WORDS_BIGENDIAN
        memcpy(dst, src + pos, take);
#else
        for (int i = 0; i < take; i++) dst[i] = src[(pos + i) ^ (width - 1)];
#endif
        c->pending -= take;
        offset += take;
    }
}

static void publish_chunk(Chunker *c, int full) {
    R_xlen_t start = c->total - c->size;
    int n = c->size;
    SEXP key = reusable(c, start, full, &n);
    if (key == R_NilValue) {
        materialize(c);
        if (full) n = boundary(c->buffer, n);
    }
    remember(c, start, n, full);
    c->emit(c->data, key == R_NilValue ? c->buffer : NULL, n, key);
    c->blocks++;
    c->size -= n;
    if (c->pending > c->size) c->pending = c->size;
    if (c->size > c->pending)
        memmove(c->buffer, c->buffer + n, c->size - c->pending);
    R_CheckUserInterrupt();
}

void rd_finish(Chunker *c) {
    if (c->size) publish_chunk(c, 0);
}

void rd_append(Chunker *c, const unsigned char *p, int n, int large, Leaf *match) {
    int limit = large ? BLOCK : LARGE;
    if (large != c->large) {
        rd_finish(c);
        c->large = large;
    } else if (c->size == limit) publish_chunk(c, 1);
    int shift = match ? match->cuts.shift : 0;
    if (c->match != match || c->shift != shift) {
        materialize(c);
        c->match = match;
        c->shift = shift;
        c->known = c->total;
    }
    while (n) {
        int space = limit - c->size;
        int take = n < space ? n : space;
        if (p) {
            ensure_space(c);
            memcpy(c->buffer + c->size, p, take);
            p += take;
        } else c->pending += take;
        c->size += take;
        c->total += take;
        n -= take;
        if (n) publish_chunk(c, 1);
    }
}
