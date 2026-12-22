#ifdef RDSTORE_NATIVE
#include "stream.h"
#include <string.h>

// STRSXP elements are immutable CHARSXPs. Keep a separate, attribute-free
// vector of those elements so a column can be updated in place. R produces
// the exact XDR bytes, including the encoding flags, lengths and NA tags.
enum { GROUP = 4096 };

typedef struct {
    int skip, used, size, runs, capacity, invalid;
    SEXP strings;
    unsigned char *bytes;
    int *large;
} Capture;

static void capture_bytes(R_outpstream_t out, void *data, int n) {
    Capture *c = out->data;
    if (!c->bytes) {
        c->used += n;
        return;
    }
    int skip = c->skip < n ? c->skip : n;
    c->skip -= skip;
    n -= skip;
    if (!n) return;
    const unsigned char *p = (const unsigned char *)data + skip;
    // Keep just the location of a long write.
    // If R changes this layout, leave the entire vector to R instead.
    if (n >= LARGE) {
        if (c->runs >= c->capacity) {
            c->invalid = 1;
            return;
        }
        SEXP string = STRING_ELT(c->strings, c->large[2 * c->runs + 1]);
        if (LENGTH(string) != n || memcmp(CHAR(string), p, n)) c->invalid = 1;
        c->large[2 * c->runs++] = c->used;
        return;
    }
    if (n > c->size - c->used) {
        c->invalid = 1;
        return;
    }
    memcpy(c->bytes + c->used, p, n);
    c->used += n;
}

static void capture_char(R_outpstream_t out, int ch) {
    unsigned char b = ch;
    capture_bytes(out, &b, 1);
}

static void serialize_group(SEXP x, Capture *c) {
    struct R_outpstream_st out;
    R_InitOutPStream(&out, c, R_pstream_xdr_format, 3, capture_char, capture_bytes,
                     NULL, R_NilValue);
    R_Serialize(x, &out);
}

static SEXP new_group(const SEXP *src, int n, int limit, Reuse *r) {
    // An empty vector measures the stream preamble and vector header,
    // including R's variable-length native encoding name.
    if (!r->string_prefix) {
        Capture prefix = {0};
        SEXP empty = PROTECT(Rf_allocVector(STRSXP, 0));
        serialize_group(empty, &prefix);
        r->string_prefix = prefix.used;
        UNPROTECT(1);
    }
    SEXP group = PROTECT(Rf_allocVector(VECSXP, 3));
    SEXP strings = PROTECT(Rf_allocVector(STRSXP, n));
    int size = 8 * n, runs = 0, total = size;
    for (int i = 0; i < n; i++) {
        SET_STRING_ELT(strings, i, src[i]);
        int len = src[i] == NA_STRING ? 0 : LENGTH(src[i]);
        if (len > limit - total) {
            UNPROTECT(2);
            return R_NilValue;
        }
        total += len;
        if (len >= LARGE) runs++;
        else size += len;
    }
    SET_VECTOR_ELT(group, 0, strings);
    SEXP bytes = PROTECT(Rf_allocVector(RAWSXP, size));
    SET_VECTOR_ELT(group, 1, bytes);
    // Each pair records an insertion offset in the short stream and the
    // index of the immutable CHARSXP that supplies the large write.
    SEXP spans = PROTECT(runs ? Rf_allocVector(INTSXP, 2 * runs) : R_NilValue);
    if (runs) {
        for (int i = 0, j = 0; i < n; i++)
            if (LENGTH(STRING_ELT(strings, i)) >= LARGE) INTEGER(spans)[2 * j++ + 1] = i;
        SET_VECTOR_ELT(group, 2, spans);
    }
    Capture c = {.skip = r->string_prefix, .size = size, .bytes = RAW(bytes),
                 .strings = strings, .capacity = runs, .large = runs ? INTEGER(spans) : NULL};
    serialize_group(strings, &c);
    UNPROTECT(4);
    if (c.invalid || c.skip || c.used != size || c.runs != runs) return R_NilValue;
    return group;
}

static int group_bytes(SEXP group) {
    int size = LENGTH(VECTOR_ELT(group, 1));
    SEXP spans = VECTOR_ELT(group, 2);
    if (spans != R_NilValue) {
        SEXP strings = VECTOR_ELT(group, 0);
        for (int j = 1; j < LENGTH(spans); j += 2)
            size += LENGTH(STRING_ELT(strings, INTEGER_ELT(spans, j)));
    }
    return size;
}

static SEXP previous_group(SEXP old, int i, const SEXP *src, int n) {
    if (old == R_NilValue || i >= XLENGTH(old)) return R_NilValue;
    SEXP group = VECTOR_ELT(old, i);
    SEXP strings = VECTOR_ELT(group, 0);
    if (XLENGTH(strings) != n ||
        memcmp(STRING_PTR_RO(strings), src, n * sizeof(SEXP))) return R_NilValue;
    return group;
}

static SEXP string_entry(SEXP cache, int pos) {
    if (pos >= XLENGTH(cache)) return R_NilValue;
    SEXP entry = VECTOR_ELT(cache, pos);
    if (TYPEOF(entry) != VECSXP || XLENGTH(entry) != 4) return R_NilValue;
    SEXP header = VECTOR_ELT(entry, 2);
    if (TYPEOF(header) != RAWSXP || XLENGTH(header) != 8 || RAW(header)[3] != STRSXP)
        return R_NilValue;
    return entry;
}

// Try the same column first, then look for a moved first group. Every
// subsequent group still needs its own complete comparison before reuse.
static SEXP find_strings(SEXP cache, int pos, const SEXP *src, int n) {
    SEXP prior = string_entry(cache, pos);
    int count = n < GROUP ? n : GROUP;
    if (prior != R_NilValue &&
        previous_group(VECTOR_ELT(prior, 0), 0, src, count) != R_NilValue) return prior;
    for (int i = 0; i < XLENGTH(cache); i++) {
        if (i == pos) continue;
        SEXP entry = string_entry(cache, i);
        if (entry != R_NilValue &&
            previous_group(VECTOR_ELT(entry, 0), 0, src, count) != R_NilValue) return entry;
    }
    return prior;
}

int rd_strings(Leaf *leaf, SEXP x, SEXP cache, Store *store, Reuse *r) {
    // Each XDR element takes eight header bytes plus its original bytes.
    // Account for the private element references separately from that size.
    if (!XLENGTH(x) || XLENGTH(x) > r->remaining / (8 + (int)sizeof(SEXP))) return 0;
    int n = LENGTH(x);
    int available = r->remaining - n * (int)sizeof(SEXP);
    if (available < BLOCK) return 0;
    const SEXP *src = STRING_PTR_RO(ALTREP(x) ? R_altrep_data1(x) : x);
    // Small labels in a large list should not search every cached column.
    if (n < GROUP) {
        int needed = BLOCK - 8 * n;
        for (int i = 0; i < n && needed > 0; i++)
            if (src[i] != NA_STRING) needed -= LENGTH(src[i]);
        if (needed > 0) return 0;
    }
    SEXP entry = find_strings(cache, r->count, src, n);
    SEXP old = entry == R_NilValue ? R_NilValue : VECTOR_ELT(entry, 0);
    int groups = (n + GROUP - 1) / GROUP;
    int size = 0, matched = 0;
    // Check the budget before retaining strings or allocating encoded data.
    // Unchanged groups need no further access to individual string contents.
    for (int i = 0; i < groups; i++) {
        int start = i * GROUP;
        int count = n - start < GROUP ? n - start : GROUP;
        SEXP group = previous_group(old, i, src + start, count);
        if (group != R_NilValue) {
            matched = 1;
            size += group_bytes(group);
        } else {
            size += 8 * count;
            for (int j = start; j < start + count; j++) {
                int len = src[j] == NA_STRING ? 0 : LENGTH(src[j]);
                if (len > available - size) return 0;
                size += len;
            }
        }
        if (size > available) return 0;
    }
    if (size < BLOCK) return 0;
    SEXP parts = PROTECT(Rf_allocVector(VECSXP, groups));
    int staged = 0;
    for (int i = 0; i < groups; i++) {
        R_CheckUserInterrupt();
        int start = i * GROUP;
        int count = n - start < GROUP ? n - start : GROUP;
        SEXP group = previous_group(old, i, src + start, count);
        if (group == R_NilValue && i)
            group = previous_group(parts, i - 1, src + start, count);
        if (group == R_NilValue)
            group = new_group(src + start, count, size - staged, r);
        if (group == R_NilValue) {
            UNPROTECT(1);
            return 0;
        }
        SET_VECTOR_ELT(parts, i, group);
        staged += group_bytes(group);
    }
    if (staged != size) {
        UNPROTECT(1);
        return 0;
    }
    SET_VECTOR_ELT(r->staged, r->count, parts);
    leaf->parts = parts;
    leaf->value = x;
    leaf->bytes = size;
    leaf->width = 1;
    leaf->entry = R_NilValue;
    if (matched && XLENGTH(VECTOR_ELT(entry, 1)) &&
        rd_available(store, VECTOR_ELT(entry, 1))) leaf->entry = entry;
    r->remaining = available - size;
    UNPROTECT(1);
    return 1;
}
#endif
