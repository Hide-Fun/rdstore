#ifdef RDSTORE_NATIVE
#include "stream.h"
#include <Rversion.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>

// Only use the byte-order conversion on ordinary IEEE binary64 hosts.
static int binary64(void) {
    static const unsigned char one[] = {
#ifdef WORDS_BIGENDIAN
        0x3f, 0xf0, 0, 0, 0, 0, 0, 0
#else
        0, 0, 0, 0, 0, 0, 0xf0, 0x3f
#endif
    };
    const double probe = 1.0;
    return sizeof(probe) == 8 && !memcmp(&probe, one, 8);
}

static int eligible(SEXP x) {
    if (TYPEOF(x) != REALSXP || (ALTREP(x) && !rd_chunked(x)) ||
        Rf_isObject(x) || Rf_isS4(x) || XLENGTH(x) < BLOCK / 8 ||
        XLENGTH(x) > MAX_MIB * BLOCK / 8) return 0;
    if (!ANY_ATTRIB(x)) return 1;
#if R_VERSION >= R_Version(4, 6, 0)
    if (R_getAttribCount(x) != 1) return 0;
#else
    if (CDR(ATTRIB(x)) != R_NilValue) return 0;
#endif
    SEXP dim = Rf_getAttrib(x, R_DimSymbol);
    return TYPEOF(dim) == INTSXP && !ALTREP(dim) && !ANY_ATTRIB(dim);
}

// A cache entry stores private native-order byte blocks, v1 keys and the
// original eight XDR header bytes. No reference to caller data survives.
static int valid_header(const unsigned char *h, int bytes) {
    unsigned int len = 0;
    for (int i = 4; i < 8; i++) len = len * 256 + h[i];
    return !h[0] && !h[1] && (h[2] == 0 || h[2] == 2) &&
           h[3] == REALSXP && len == (unsigned int)bytes / 8;
}

// A sample can select a candidate after reordering. The writer still
// compares every byte before reusing any key, even for the same R object.
static int match_layout(Leaf *leaf, SEXP entry, int sample) {
    if (TYPEOF(entry) != VECSXP || XLENGTH(entry) != 3) return 0;
    SEXP parts = VECTOR_ELT(entry, 0);
    SEXP keys = VECTOR_ELT(entry, 1);
    SEXP header = VECTOR_ELT(entry, 2);
    if (TYPEOF(header) != RAWSXP || XLENGTH(header) != 8 ||
        TYPEOF(parts) != VECSXP || TYPEOF(keys) != STRSXP ||
        XLENGTH(parts) != XLENGTH(keys) || !XLENGTH(keys) ||
        XLENGTH(keys) > MAX_MIB) return 0;
    const unsigned char *h = RAW(header);
    if (!valid_header(h, leaf->bytes) || (h[2] == 2) != !!ANY_ATTRIB(leaf->value))
        return 0;

    int body = 0;
    for (int i = 0; i < LENGTH(keys); i++) {
        SEXP part = VECTOR_ELT(parts, i);
        if (TYPEOF(part) != RAWSXP || !XLENGTH(part) || XLENGTH(part) > BLOCK ||
            XLENGTH(part) % 8 || (i + 1 < LENGTH(keys) && LENGTH(part) != BLOCK))
            return 0;
        if (i == 0 && sample) {
            // Avoid the beginning and end, common locations for scalar edits.
            const int offset = BLOCK / 2;
            if (LENGTH(part) < offset + 32 ||
                memcmp(RAW(part) + offset, rd_at(leaf->value, offset / 8), 32)) return 0;
        }
        body += LENGTH(part);
    }
    int tail = leaf->bytes - body;
    if (tail < 0 || tail >= LARGE) return 0;
    leaf->entry = entry;
    leaf->body = body;
    leaf->tail = tail;
    memcpy(leaf->header, h, 8);
    return 1;
}

static int baseline(Leaf *leaf, SEXP cache, int at) {
    SEXP previous = at < XLENGTH(cache) ? VECTOR_ELT(cache, at) : R_NilValue;
    if (match_layout(leaf, previous, 1)) return 1;
    for (R_xlen_t i = 0; i < XLENGTH(cache); i++) {
        if (i != at && match_layout(leaf, VECTOR_ELT(cache, i), 1)) return 1;
    }
    // An edit may have changed the sample. Try the previous position anyway.
    return match_layout(leaf, previous, 0);
}

// Inspect only the selected entry, even if a new store is entirely empty.
static int available(SEXP entry, int dir) {
    SEXP keys = VECTOR_ELT(entry, 1);
    for (int i = 0; i < LENGTH(keys); i++) {
        const char *key = CHAR(STRING_ELT(keys, i));
        struct stat info;
        if (strlen(key) != 64 || strspn(key, "0123456789abcdef") != 64 ||
            fstatat(dir, key, &info, 0) || !S_ISREG(info.st_mode)) return 0;
    }
    return 1;
}

// Private one-byte markers identify only the exact serializer callback.
// On the first pass retain the real vector so R supplies the v1 boundaries.
static SEXP prepare(SEXP x, SEXP cache, int dir, Reuse *r, int depth) {
    if (depth > MAX_DEPTH || r->remaining < BLOCK) return x;
    if (TYPEOF(x) == VECSXP && !ALTREP(x) && !Rf_isS4(x)) {
        PROTECT_INDEX index;
        SEXP copy;
        PROTECT_WITH_INDEX(copy = x, &index);
        for (R_xlen_t i = 0; i < XLENGTH(x) && r->remaining >= BLOCK; i++) {
            SEXP item = VECTOR_ELT(x, i);
            SEXP child = PROTECT(prepare(item, cache, dir, r, depth + 1));
            if (child != item) {
                if (copy == x) REPROTECT(copy = Rf_shallow_duplicate(x), index);
                SET_VECTOR_ELT(copy, i, child);
            }
            UNPROTECT(1);
        }
        UNPROTECT(1);
        return copy;
    }
    if (!eligible(x) || XLENGTH(x) > r->remaining / 8) return x;
    int at = r->count++;
    Leaf *leaf = &r->leaves[at];
    leaf->value = x;
    leaf->bytes = (int)XLENGTH(x) * 8;
    r->remaining -= leaf->bytes;
    leaf->marker = PROTECT(Rf_allocVector(RAWSXP, 1));
    RAW(leaf->marker)[0] = 0;
    if (baseline(leaf, cache, at) && available(leaf->entry, dir)) {
        SHALLOW_DUPLICATE_ATTRIB(leaf->marker, x);
        UNPROTECT(1);
        return leaf->marker;
    }
    leaf->entry = R_NilValue;
    leaf->body = leaf->tail = 0;
    SEXP pair = PROTECT(Rf_allocVector(VECSXP, 2));
    SET_VECTOR_ELT(pair, 0, leaf->marker);
    SET_VECTOR_ELT(pair, 1, x);
    UNPROTECT(2);
    return pair;
}

SEXP rd_prepare(SEXP x, SEXP cache, int dir, Reuse *r) {
    if (TYPEOF(cache) != VECSXP || !binary64()) return x;
    SEXP option = Rf_GetOption1(Rf_install("rdstore.reuse_mib"));
    int mib = DEFAULT_MIB;
    if (option != R_NilValue) {
        if ((TYPEOF(option) != INTSXP && TYPEOF(option) != REALSXP) ||
            XLENGTH(option) != 1) Rf_error("Invalid rdstore.reuse_mib");
        double limit = Rf_asReal(option);
        if (!R_FINITE(limit) || limit < 1 || limit > MAX_MIB || limit != (int)limit)
            Rf_error("rdstore.reuse_mib must be an integer from 1 to %d", MAX_MIB);
        mib = (int)limit;
    }
    // Every accepted leaf consumes at least one MiB of the payload budget.
    r->remaining = mib * BLOCK;
    r->leaves = (Leaf *)R_alloc(mib, sizeof(Leaf));
    memset(r->leaves, 0, mib * sizeof(Leaf));
    return prepare(x, cache, dir, r, 0);
}

SEXP rd_cache(Reuse *r, SEXP ids) {
    if (!r->count) return R_NilValue;
    SEXP entries = PROTECT(Rf_allocVector(VECSXP, r->count));
    int stored = 0;
    for (int i = 0; i < r->count; i++) {
        Leaf *leaf = &r->leaves[i];
        int n = (leaf->body + BLOCK - 1) / BLOCK;
        if (!n || leaf->bytes - leaf->body != leaf->tail ||
            !valid_header(leaf->header, leaf->bytes) ||
            leaf->start + n > XLENGTH(ids)) continue;
        SEXP entry = PROTECT(Rf_allocVector(VECSXP, 3));
        SEXP keys = PROTECT(Rf_allocVector(STRSXP, n));
        for (int k = 0; k < n; k++)
            SET_STRING_ELT(keys, k, STRING_ELT(ids, leaf->start + k));
        SET_VECTOR_ELT(entry, 0, Rf_lengthgets(leaf->parts, n));
        SET_VECTOR_ELT(entry, 1, keys);
        SET_VECTOR_ELT(entry, 2, Rf_allocVector(RAWSXP, 8));
        memcpy(RAW(VECTOR_ELT(entry, 2)), leaf->header, 8);
        SET_VECTOR_ELT(entries, i, entry);
        stored++;
        UNPROTECT(2);
    }
    UNPROTECT(1);
    return stored ? entries : R_NilValue;
}
#endif
