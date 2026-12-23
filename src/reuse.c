#ifdef RDSTORE_NATIVE
#include "stream.h"
#include <Rversion.h>
#include <stddef.h>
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

// Eligibility depends on the in-memory representation.
// Check the complex layout before treating its components as binary64.
static int element_width(SEXP x) {
    switch (TYPEOF(x)) {
    case RAWSXP: return 1;
    case LGLSXP:
    case INTSXP: return sizeof(int) == 4 ? 4 : 0;
    case REALSXP: return 8;
    case CPLXSXP:
        return sizeof(Rcomplex) == 16 && offsetof(Rcomplex, r) == 0 &&
               offsetof(Rcomplex, i) == 8 ? 16 : 0;
    default: return 0;
    }
}

// structure() and names<- may wrap an ordinary vector to share its data.
// Match base R's wrapper_Serialized_state in altclasses.c. A wrapped ALTREP
// or useful sortedness/NA metadata requires R's own ALTREP representation.
static int plain_wrapper(SEXP x) {
#if R_VERSION >= R_Version(4, 6, 0)
    SEXP name = R_altrep_class_name(x);
    SEXP package = R_altrep_class_package(x);
#else
    SEXP info = ATTRIB(ALTREP_CLASS(x));
    SEXP name = CAR(info);
    SEXP package = CADR(info);
#endif
    if (package != Rf_install("base")) return 0;
    const char *wrapper;
    switch (TYPEOF(x)) {
    case RAWSXP: wrapper = "wrap_raw"; break;
    case LGLSXP: wrapper = "wrap_logical"; break;
    case INTSXP: wrapper = "wrap_integer"; break;
    case REALSXP: wrapper = "wrap_real"; break;
    case CPLXSXP: wrapper = "wrap_complex"; break;
    case STRSXP: wrapper = "wrap_string"; break;
    case VECSXP: wrapper = "wrap_list"; break;
    default: return 0;
    }
    if (name != Rf_install(wrapper)) return 0;
    SEXP data = R_altrep_data1(x);
    SEXP meta = R_altrep_data2(x);
    return TYPEOF(data) == TYPEOF(x) && !ALTREP(data) &&
           TYPEOF(meta) == INTSXP && !ALTREP(meta) && XLENGTH(meta) == 2 &&
           INTEGER_ELT(meta, 0) == UNKNOWN_SORTEDNESS && INTEGER_ELT(meta, 1) == 0;
}

// Fixed-width entries store native-order byte blocks. Character entries
// store immutable strings and their XDR records. Both retain v1 keys and
// the vector header independently of the caller's mutable vector.
static int valid_header(const unsigned char *h, const Leaf *leaf) {
    unsigned int len = 0;
    for (int i = 4; i < 8; i++) len = len * 256 + h[i];
    // Match the S4, object and attribute bits as well as the payload.
    // Other flags are not safe to reconstruct from a one-byte marker.
    int flags = !!Rf_isObject(leaf->value) + 2 * !!ANY_ATTRIB(leaf->value);
    return !h[0] && h[1] == !!Rf_isS4(leaf->value) && h[2] == flags &&
           h[3] == TYPEOF(leaf->value) && len == (unsigned int)XLENGTH(leaf->value);
}

// A sample can select a candidate after reordering. The writer still
// compares every byte before reusing any key, even for the same R object.
static int match_layout(Leaf *leaf, SEXP entry, int sample) {
    if (entry == R_NilValue) return 0;
    SEXP parts = VECTOR_ELT(entry, 0);
    SEXP keys = VECTOR_ELT(entry, 1);
    SEXP header = VECTOR_ELT(entry, 2);
    SEXP offset = VECTOR_ELT(entry, 3);
    int unit = rd_unit(leaf);
    if (TYPEOF(header) != RAWSXP || XLENGTH(header) != 8 ||
        TYPEOF(offset) != INTSXP || XLENGTH(offset) != 1 ||
        TYPEOF(parts) != VECSXP || TYPEOF(keys) != STRSXP ||
        !XLENGTH(parts) || XLENGTH(parts) > MAX_MIB * BLOCK / unit ||
        (XLENGTH(entry) == 4 && XLENGTH(parts) != XLENGTH(keys))) return 0;
    const unsigned char *h = RAW(header);
    if (!valid_header(h, leaf)) return 0;
    int head = INTEGER_ELT(offset, 0);
    if (head < 0 || head >= LARGE || (unit == BLOCK && head)) return 0;
    int body = 0;
    for (int i = 0; i < LENGTH(parts); i++) {
        SEXP part = VECTOR_ELT(parts, i);
        if (TYPEOF(part) != RAWSXP) return 0;
        if (unit == LARGE) {
            // Unaligned blocks include both boundary words in the cache.
            if (XLENGTH(part) != LARGE + (head % leaf->width ? leaf->width : 0)) return 0;
            body += LARGE;
        } else {
            if (!XLENGTH(part) || XLENGTH(part) > BLOCK || XLENGTH(part) % leaf->width ||
                (i + 1 < LENGTH(parts) && LENGTH(part) != BLOCK)) return 0;
            body += LENGTH(part);
        }
        if (i == 0 && sample) {
            const unsigned char *p = rd_data(leaf) + head - head % leaf->width;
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

static SEXP prepare(SEXP x, SEXP cache, Store *store, Reuse *r, int depth);

// R validates or transforms these attributes on assignment. Leave them
// intact, in particular compact row names and dimension labels.
static int structural(SEXP name) {
    return name == R_ClassSymbol || name == R_NamesSymbol ||
           name == R_DimSymbol || name == R_DimNamesSymbol ||
           name == R_RowNamesSymbol || name == R_TspSymbol ||
           name == Rf_install("comment");
}

// R serializes vector attributes after the payload. Visit slots and other
// user attributes in that order, replacing them only on a private proxy.
// A warm atomic marker already carries a shallow copy of the attributes.
static SEXP prepare_attributes(SEXP x, SEXP copy, SEXP cache, Store *store,
                               Reuse *r, int depth) {
    if (!ANY_ATTRIB(x) || r->remaining < BLOCK || depth == MAX_DEPTH) return copy;
    PROTECT_INDEX index;
    PROTECT_WITH_INDEX(copy, &index);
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
        if (structural(name)) continue;
        SEXP item = Rf_getAttrib(x, name);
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

static SEXP prepare_list(SEXP x, SEXP cache, Store *store, Reuse *r, int depth) {
    if (depth == MAX_DEPTH) return x;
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
    SEXP result = prepare_attributes(x, copy, cache, store, r, depth);
    UNPROTECT(1);
    return result;
}

// Private one-byte markers identify only the exact serializer callback.
// On a fixed-width miss R supplies the boundaries in the main stream.
// Character groups are already serialized before placing their marker.
static SEXP prepare(SEXP x, SEXP cache, Store *store, Reuse *r, int depth) {
    if (depth > MAX_DEPTH || r->remaining < BLOCK) return x;
    if (ALTREP(x) && !plain_wrapper(x)) return x;
    if (TYPEOF(x) == VECSXP || TYPEOF(x) == EXPRSXP)
        return prepare_list(x, cache, store, r, depth);
    if (TYPEOF(x) == OBJSXP) return prepare_attributes(x, x, cache, store, r, depth);
    int at = r->count;
    Leaf *leaf = &r->leaves[at];
    int text = TYPEOF(x) == STRSXP;
    if (text) {
        if (!rd_strings(leaf, x, cache, store, r)) return x;
    } else {
        int width = element_width(x);
        // Never duplicate an oversized vector just to reach its attributes.
        if (!width || XLENGTH(x) > r->remaining / width) return x;
        if (XLENGTH(x) < BLOCK / width)
            return prepare_attributes(x, x, cache, store, r, depth);
        leaf->value = x;
        leaf->width = width;
        leaf->bytes = (int)XLENGTH(x) * width;
        r->remaining -= leaf->bytes;
    }
    r->count++;
    leaf->marker = PROTECT(Rf_allocVector(RAWSXP, 1));
    RAW(leaf->marker)[0] = 0;
    if (text || (baseline(leaf, cache, at) &&
                 rd_available(store, VECTOR_ELT(leaf->entry, 1)))) {
        SHALLOW_DUPLICATE_ATTRIB(leaf->marker, x);
        prepare_attributes(x, leaf->marker, cache, store, r, depth);
        UNPROTECT(1);
        return leaf->marker;
    }
    leaf->entry = R_NilValue;
    leaf->head = leaf->body = leaf->tail = 0;
    SEXP pair = PROTECT(Rf_allocVector(VECSXP, 2));
    SET_VECTOR_ELT(pair, 0, leaf->marker);
    SET_VECTOR_ELT(pair, 1, prepare_attributes(x, x, cache, store, r, depth));
    UNPROTECT(2);
    return pair;
}

// Only the content layout has a fifth field mapping payload offsets to
// physical keys. Changing layouts starts a fresh cache for the next save.
static int compatible(SEXP cache, int content) {
    for (R_xlen_t i = 0; i < XLENGTH(cache); i++) {
        SEXP entry = VECTOR_ELT(cache, i);
        if (entry == R_NilValue) continue;
        if (TYPEOF(entry) != VECSXP || XLENGTH(entry) != 4 + content) return 0;
        if (!content) continue;
        SEXP keys = VECTOR_ELT(entry, 1);
        SEXP bounds = VECTOR_ELT(entry, 4);
        if (TYPEOF(keys) != STRSXP || TYPEOF(bounds) != INTSXP ||
            XLENGTH(bounds) != XLENGTH(keys) + 1 ||
            XLENGTH(keys) > MAX_MIB * BLOCK / (LARGE / 2) + 4) return 0;
        const int *offsets = INTEGER_RO(bounds);
        if (offsets[0] < 0 || offsets[LENGTH(keys)] > 2 * MAX_MIB * BLOCK + 1) return 0;
        for (int k = 1; k < LENGTH(bounds); k++)
            if (offsets[k] / 2 <= offsets[k - 1] / 2) return 0;
    }
    return 1;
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
    SEXP prior = PROTECT(compatible(cache, r->content) ? cache : Rf_allocVector(VECSXP, 0));
    SEXP proxy = prepare(x, prior, store, r, 0);
    UNPROTECT(1);
    return proxy;
}

SEXP rd_cache(Reuse *r, SEXP ids) {
    if (!r->count) return R_NilValue;
    SEXP entries = PROTECT(Rf_allocVector(VECSXP, r->count));
    int stored = 0;
    for (int i = 0; i < r->count; i++) {
        Leaf *leaf = &r->leaves[i];
        int text = TYPEOF(leaf->value) == STRSXP;
        int unit = rd_unit(leaf);
        int n = text ? leaf->string_keys : (leaf->body + unit - 1) / unit;
        if (!text) {
            if (unit == LARGE && leaf->entry == R_NilValue && leaf->seen != leaf->bytes)
                continue;
            if (!n || leaf->bytes - leaf->head - leaf->body != leaf->tail) continue;
        }
        int count = r->content ? leaf->cuts.count : n;
        R_xlen_t start = r->content ? leaf->cuts.first : leaf->start;
        if (count < 0 || !valid_header(leaf->header, leaf) ||
            start + count > XLENGTH(ids)) continue;
        SEXP entry = PROTECT(Rf_allocVector(VECSXP, r->content ? 5 : 4));
        SEXP keys = PROTECT(Rf_allocVector(STRSXP, count));
        for (int k = 0; k < count; k++)
            SET_STRING_ELT(keys, k, STRING_ELT(ids, start + k));
        if (r->content) {
            SEXP bounds = PROTECT(Rf_allocVector(INTSXP, count + 1));
            if (count) memcpy(INTEGER(bounds), leaf->cuts.offsets, (count + 1) * sizeof(int));
            else INTEGER(bounds)[0] = 0;
            SET_VECTOR_ELT(entry, 4, bounds);
            UNPROTECT(1);
        }
        SET_VECTOR_ELT(entry, 0, text ? leaf->parts : Rf_lengthgets(leaf->parts, n));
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
