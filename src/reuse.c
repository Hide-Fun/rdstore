#ifdef RDSTORE_NATIVE
#include "stream.h"
#include <Rversion.h>
#include <string.h>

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

static R_xlen_t attribute_count(SEXP x) {
#if R_VERSION >= R_Version(4, 6, 0)
    return R_getAttribCount(x);
#else
    return Rf_xlength(ATTRIB(x));
#endif
}

// Dimensions and labels are serialized afresh. The cache never retains them.
static int plain_attributes(SEXP x) {
    if (!ANY_ATTRIB(x)) return 1;
    SEXP dim = Rf_getAttrib(x, R_DimSymbol);
    if (TYPEOF(dim) != INTSXP || ALTREP(dim) || ANY_ATTRIB(dim)) return 0;
    R_xlen_t count = attribute_count(x);
    if (count == 1) return 1;
    if (count != 2) return 0;
    SEXP names = Rf_getAttrib(x, R_DimNamesSymbol);
    if (TYPEOF(names) != VECSXP || ALTREP(names) || Rf_isObject(names) ||
        XLENGTH(names) != XLENGTH(dim)) return 0;
    if (ANY_ATTRIB(names) && (attribute_count(names) != 1 ||
        TYPEOF(Rf_getAttrib(names, R_NamesSymbol)) != STRSXP)) return 0;
    for (R_xlen_t i = 0; i < XLENGTH(names); i++) {
        SEXP labels = VECTOR_ELT(names, i);
        if (labels != R_NilValue && (TYPEOF(labels) != STRSXP || ANY_ATTRIB(labels)))
            return 0;
    }
    return 1;
}

static int eligible_bytes(SEXP x, int remaining) {
    int width;
    if (TYPEOF(x) == INTSXP && !ALTREP(x) && sizeof(int) == 4) width = 4;
    else if (TYPEOF(x) == REALSXP && (!ALTREP(x) || rd_chunked(x))) width = 8;
    else return 0;
    if (Rf_isObject(x) || Rf_isS4(x) || XLENGTH(x) < BLOCK / width ||
        XLENGTH(x) > remaining / width || !plain_attributes(x)) return 0;
    return (int)XLENGTH(x) * width;
}

// A cache entry stores private native-order byte blocks, v1 keys and the
// original eight XDR header bytes. No reference to caller data survives.
static int valid_header(const unsigned char *h, const Leaf *leaf) {
    unsigned int len = 0;
    for (int i = 4; i < 8; i++) len = len * 256 + h[i];
    int width = TYPEOF(leaf->value) == INTSXP ? 4 : 8;
    return !h[0] && !h[1] && (h[2] == 0 || h[2] == 2) &&
           h[3] == TYPEOF(leaf->value) && len == (unsigned int)(leaf->bytes / width);
}

// A sample can select a candidate after reordering. The writer still
// compares every byte before reusing any key, even for the same R object.
static int match_layout(Leaf *leaf, SEXP entry, int sample) {
    if (TYPEOF(entry) != VECSXP || XLENGTH(entry) != 4) return 0;
    SEXP parts = VECTOR_ELT(entry, 0);
    SEXP keys = VECTOR_ELT(entry, 1);
    SEXP header = VECTOR_ELT(entry, 2);
    SEXP offset = VECTOR_ELT(entry, 3);
    int unit = rd_unit(leaf);
    if (TYPEOF(header) != RAWSXP || XLENGTH(header) != 8 ||
        TYPEOF(offset) != INTSXP || XLENGTH(offset) != 1 ||
        TYPEOF(parts) != VECSXP || TYPEOF(keys) != STRSXP ||
        XLENGTH(parts) != XLENGTH(keys) || !XLENGTH(keys) ||
        XLENGTH(keys) > MAX_MIB * BLOCK / unit) return 0;
    const unsigned char *h = RAW(header);
    if (!valid_header(h, leaf) || (h[2] == 2) != !!ANY_ATTRIB(leaf->value))
        return 0;
    int head = INTEGER_ELT(offset, 0);
    if (head < 0 || head >= LARGE || (unit == BLOCK && head)) return 0;
    int body = 0;
    for (int i = 0; i < LENGTH(keys); i++) {
        SEXP part = VECTOR_ELT(parts, i);
        if (TYPEOF(part) != RAWSXP) return 0;
        if (unit == LARGE) {
            // An unaligned block covers fragments of two boundary integers.
            if (XLENGTH(part) != LARGE + (head % 4 ? 4 : 0)) return 0;
            body += LARGE;
        } else {
            if (!XLENGTH(part) || XLENGTH(part) > BLOCK || XLENGTH(part) % 8 ||
                (i + 1 < LENGTH(keys) && LENGTH(part) != BLOCK)) return 0;
            body += LENGTH(part);
        }
        if (i == 0 && sample) {
            const unsigned char *p = unit == LARGE ?
                (const unsigned char *)(INTEGER_RO(leaf->value) + head / 4) :
                (const unsigned char *)rd_at(leaf->value, 0);
            if (LENGTH(part) < unit / 2 + 32 ||
                memcmp(RAW(part) + unit / 2, p + unit / 2, 32)) return 0;
        }
    }
    int tail = leaf->bytes - head - body;
    if (tail < 0 || tail >= LARGE) return 0;
    leaf->entry = entry;
    leaf->head = head;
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

// Only enter known value slots. In particular, do not walk arbitrary S4
// attributes, reference objects, environments or cached factorizations.
static int instance(SEXP x, const char *package, const char *name) {
    if (TYPEOF(x) != OBJSXP || !Rf_isS4(x)) return 0;
    SEXP cls = Rf_getAttrib(x, R_ClassSymbol);
    if (TYPEOF(cls) != STRSXP || XLENGTH(cls) != 1 || ALTREP(cls) ||
        strcmp(CHAR(STRING_ELT(cls, 0)), name)) return 0;
    SEXP pkg = Rf_getAttrib(cls, R_PackageSymbol);
    return TYPEOF(pkg) == STRSXP && XLENGTH(pkg) == 1 && !ALTREP(pkg) &&
           !strcmp(CHAR(STRING_ELT(pkg, 0)), package);
}

static SEXP prepare(SEXP x, SEXP cache, Store *store, Reuse *r, int depth);

// Build a shallow proxy only along the path to an eligible assay.
static SEXP replace_slot(SEXP x, SEXP name, SEXP value) {
    SEXP copy = PROTECT(Rf_shallow_duplicate(x));
    Rf_setAttrib(copy, name, value);
    UNPROTECT(1);
    return copy;
}

static SEXP prepare_assays(SEXP x, SEXP cache, Store *store, Reuse *r, int depth) {
    SEXP assays = Rf_install("assays");
    SEXP data = Rf_install("data");
    SEXP list_data = Rf_install("listData");
    SEXP a = Rf_getAttrib(x, assays);
    if (!instance(a, "SummarizedExperiment", "SimpleAssays")) return x;
    SEXP d = Rf_getAttrib(a, data);
    if (!instance(d, "S4Vectors", "SimpleList")) return x;
    SEXP items = Rf_getAttrib(d, list_data);
    if (TYPEOF(items) != VECSXP || Rf_isObject(items)) return x;
    SEXP values = PROTECT(prepare(items, cache, store, r, depth + 3));
    if (items == values) {
        UNPROTECT(1);
        return x;
    }
    SEXP list = PROTECT(replace_slot(d, list_data, values));
    SEXP container = PROTECT(replace_slot(a, data, list));
    SEXP result = replace_slot(x, assays, container);
    UNPROTECT(3);
    return result;
}

static SEXP prepare_sparse(SEXP x, SEXP cache, Store *store, Reuse *r, int depth) {
    // Markers must follow serialization order, including for reordered slots.
    PROTECT_INDEX index;
    SEXP copy;
    PROTECT_WITH_INDEX(copy = x, &index);
#if R_VERSION >= R_Version(4, 6, 0)
    SEXP names = PROTECT(R_getAttribNames(x));
    for (R_xlen_t i = 0; i < XLENGTH(names); i++) {
        SEXP name = Rf_installChar(STRING_ELT(names, i));
#else
    SEXP attributes = PROTECT(ATTRIB(x));
    for (SEXP it = attributes; it != R_NilValue; it = CDR(it)) {
        SEXP name = TAG(it);
#endif
        if (r->remaining < BLOCK) break;
        if (name != Rf_install("i") && name != Rf_install("j") &&
            name != Rf_install("p") && name != Rf_install("x")) continue;
        SEXP item = Rf_getAttrib(x, name);
        if (TYPEOF(item) != (name == Rf_install("x") ? REALSXP : INTSXP)) continue;
        SEXP child = PROTECT(prepare(item, cache, store, r, depth + 1));
        if (child != item) {
            if (copy == x) REPROTECT(copy = Rf_shallow_duplicate(x), index);
            Rf_setAttrib(copy, name, child);
        }
        UNPROTECT(1);
    }
    UNPROTECT(2);
    return copy;
}

// Private one-byte markers identify only the exact serializer callback.
// On the first pass retain the real vector so R supplies the v1 boundaries.
static SEXP prepare(SEXP x, SEXP cache, Store *store, Reuse *r, int depth) {
    if (depth > MAX_DEPTH || r->remaining < BLOCK) return x;
    if (TYPEOF(x) == OBJSXP) {
        if (instance(x, "Matrix", "dgCMatrix") || instance(x, "Matrix", "dgRMatrix") ||
            instance(x, "Matrix", "dgTMatrix"))
            return prepare_sparse(x, cache, store, r, depth);
        if (instance(x, "SummarizedExperiment", "SummarizedExperiment") ||
            instance(x, "SummarizedExperiment", "RangedSummarizedExperiment"))
            return prepare_assays(x, cache, store, r, depth);
        return x;
    }
    if (TYPEOF(x) == VECSXP && !ALTREP(x) && !Rf_isS4(x)) {
        PROTECT_INDEX index;
        SEXP copy;
        PROTECT_WITH_INDEX(copy = x, &index);
        for (R_xlen_t i = 0; i < XLENGTH(x) && r->remaining >= BLOCK; i++) {
            SEXP item = VECTOR_ELT(x, i);
            SEXP child = PROTECT(prepare(item, cache, store, r, depth + 1));
            if (child != item) {
                if (copy == x) REPROTECT(copy = Rf_shallow_duplicate(x), index);
                SET_VECTOR_ELT(copy, i, child);
            }
            UNPROTECT(1);
        }
        UNPROTECT(1);
        return copy;
    }
    int bytes = eligible_bytes(x, r->remaining);
    if (!bytes) return x;
    int at = r->count++;
    Leaf *leaf = &r->leaves[at];
    leaf->value = x;
    leaf->bytes = bytes;
    r->remaining -= leaf->bytes;
    leaf->marker = PROTECT(Rf_allocVector(RAWSXP, 1));
    RAW(leaf->marker)[0] = 0;
    if (baseline(leaf, cache, at) && rd_available(store, VECTOR_ELT(leaf->entry, 1))) {
        SHALLOW_DUPLICATE_ATTRIB(leaf->marker, x);
        UNPROTECT(1);
        return leaf->marker;
    }
    leaf->entry = R_NilValue;
    leaf->head = leaf->body = leaf->tail = 0;
    SEXP pair = PROTECT(Rf_allocVector(VECSXP, 2));
    SET_VECTOR_ELT(pair, 0, leaf->marker);
    SET_VECTOR_ELT(pair, 1, x);
    UNPROTECT(2);
    return pair;
}

SEXP rd_prepare(SEXP x, SEXP cache, Store *store, Reuse *r) {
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
    return prepare(x, cache, store, r, 0);
}

SEXP rd_cache(Reuse *r, SEXP ids) {
    if (!r->count) return R_NilValue;
    SEXP entries = PROTECT(Rf_allocVector(VECSXP, r->count));
    int stored = 0;
    for (int i = 0; i < r->count; i++) {
        Leaf *leaf = &r->leaves[i];
        int unit = rd_unit(leaf);
        int n = (leaf->body + unit - 1) / unit;
        if (unit == LARGE && leaf->entry == R_NilValue && leaf->seen != leaf->bytes)
            continue;
        if (!n || leaf->bytes - leaf->head - leaf->body != leaf->tail ||
            !valid_header(leaf->header, leaf) ||
            leaf->start + n > XLENGTH(ids)) continue;
        SEXP entry = PROTECT(Rf_allocVector(VECSXP, 4));
        SEXP keys = PROTECT(Rf_allocVector(STRSXP, n));
        for (int k = 0; k < n; k++)
            SET_STRING_ELT(keys, k, STRING_ELT(ids, leaf->start + k));
        SET_VECTOR_ELT(entry, 0, Rf_lengthgets(leaf->parts, n));
        SET_VECTOR_ELT(entry, 1, keys);
        SET_VECTOR_ELT(entry, 2, Rf_allocVector(RAWSXP, 8));
        memcpy(RAW(VECTOR_ELT(entry, 2)), leaf->header, 8);
        SET_VECTOR_ELT(entry, 3, Rf_ScalarInteger(leaf->head));
        SET_VECTOR_ELT(entries, i, entry);
        stored++;
        UNPROTECT(2);
    }
    UNPROTECT(1);
    return stored ? entries : R_NilValue;
}
#endif
