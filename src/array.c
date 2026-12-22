#ifdef RDSTORE_EXPERIMENTAL_ALTREP
#include "stream.h"
#include <Rversion.h>
#include <R_ext/Altrep.h>
#include <R_ext/Utils.h>
#include <string.h>

// Immutable chunks are shared by duplicates. A pointer request can force a
// private contiguous copy, which then becomes authoritative for this object.
enum { CHUNK = BLOCK / sizeof(double) };
static R_altrep_class_t cls;

int rd_chunked(SEXP x) {
    return ALTREP(x) && R_altrep_inherits(x, cls);
}

static R_xlen_t array_length(SEXP x) {
    SEXP flat = R_altrep_data2(x);
    return flat == R_NilValue ? XLENGTH(VECTOR_ELT(R_altrep_data1(x), 0)) : XLENGTH(flat);
}

const double *rd_at(SEXP x, R_xlen_t i) {
    if (!rd_chunked(x)) return REAL_RO(x) + i;
    SEXP flat = R_altrep_data2(x);
    if (flat != R_NilValue) return REAL_RO(flat) + i;
    SEXP parts = R_altrep_data1(x);
    SEXP part = VECTOR_ELT(parts, 1 + i / CHUNK);
    if (part == R_NilValue) return REAL_RO(VECTOR_ELT(parts, 0)) + i;
    return REAL_RO(part) + i % CHUNK;
}

static double array_elt(SEXP x, R_xlen_t i) {
    return *rd_at(x, i);
}

static R_xlen_t array_region(SEXP x, R_xlen_t i, R_xlen_t n, double *dst) {
    R_xlen_t len = array_length(x);
    if (i >= len) return 0;
    if (n > len - i) n = len - i;
    R_xlen_t done = 0;
    while (done < n) {
        R_xlen_t take = CHUNK - i % CHUNK;
        if (take > n - done) take = n - done;
        memcpy(dst + done, rd_at(x, i), take * sizeof(double));
        done += take;
        i += take;
    }
    return done;
}

static void *array_ptr(SEXP x, Rboolean write) {
    (void)write;
    SEXP flat = R_altrep_data2(x);
    if (flat == R_NilValue) {
        R_xlen_t n = array_length(x);
        flat = PROTECT(Rf_allocVector(REALSXP, n));
        array_region(x, 0, n, REAL(flat));
        R_set_altrep_data2(x, flat);
        R_set_altrep_data1(x, R_NilValue);
        UNPROTECT(1);
    }
    return REAL(flat);
}

static const void *array_ptr_or_null(SEXP x) {
    SEXP flat = R_altrep_data2(x);
    return flat == R_NilValue ? NULL : REAL_RO(flat);
}

static SEXP array_copy(SEXP x, Rboolean deep) {
    (void)deep;
    SEXP flat = R_altrep_data2(x);
    SEXP y = PROTECT(flat == R_NilValue ?
        R_new_altrep(cls, R_altrep_data1(x), R_NilValue) : Rf_duplicate(flat));
    SHALLOW_DUPLICATE_ATTRIB(y, x);
    UNPROTECT(1);
    return y;
}

SEXP rd_array(SEXP x) {
    if (TYPEOF(x) != REALSXP || ALTREP(x) || XLENGTH(x) < CHUNK ||
        XLENGTH(x) > (R_xlen_t)MAX_MIB * CHUNK || Rf_isObject(x))
        Rf_error("Expected an ordinary double matrix within the cache limit");
    R_xlen_t n = (XLENGTH(x) + CHUNK - 1) / CHUNK;
    SEXP parts = PROTECT(Rf_allocVector(VECSXP, n + 1));
    // A caller can still overwrite a shared column by reference.
    SET_VECTOR_ELT(parts, 0, Rf_duplicate(x));
    SEXP y = PROTECT(R_new_altrep(cls, parts, R_NilValue));
    SHALLOW_DUPLICATE_ATTRIB(y, x);
    UNPROTECT(2);
    return y;
}

SEXP rd_replace(SEXP x, SEXP index, SEXP value) {
    // Interpreted replacement can pass a deferred wrapper around a
    // shared value. Recognize only base's known wrapper and our own data.
    SEXP original = x;
#if R_VERSION >= R_Version(4, 6, 0)
    if (ALTREP(x) && R_altrep_class_name(x) == Rf_install("wrap_real") &&
        R_altrep_class_package(x) == Rf_install("base") &&
        rd_chunked(R_altrep_data1(x)) && XLENGTH(x) == XLENGTH(R_altrep_data1(x)))
        x = R_altrep_data1(x);
#endif
    if (!rd_chunked(x)) return R_NilValue;
    if (TYPEOF(index) != INTSXP || XLENGTH(index) != 1 ||
        TYPEOF(value) != REALSXP || XLENGTH(value) != 1)
        Rf_error("Expected a chunked array, one integer index and one double");
    int i = INTEGER_ELT(index, 0);
    if (i < 1 || i > array_length(x)) Rf_error("Index out of bounds");
    i--;
    int start = i - i % CHUNK;
    int len = (int)array_length(x) - start;
    if (len > CHUNK) len = CHUNK;
    SEXP base = R_altrep_data2(x);
    SEXP parts;
    if (base == R_NilValue) {
        parts = PROTECT(Rf_shallow_duplicate(R_altrep_data1(x)));
    } else {
        // A previously writable pointer must never alias a new snapshot.
        parts = PROTECT(Rf_allocVector(VECSXP, 1 + (array_length(x) + CHUNK - 1) / CHUNK));
        SET_VECTOR_ELT(parts, 0, Rf_duplicate(base));
    }
    SEXP part = PROTECT(Rf_allocVector(REALSXP, len));
    memcpy(REAL(part), rd_at(x, start), len * sizeof(double));
    REAL(part)[i - start] = REAL_ELT(value, 0);
    SET_VECTOR_ELT(parts, 1 + i / CHUNK, part);
    SEXP y = PROTECT(R_new_altrep(cls, parts, R_NilValue));
    SHALLOW_DUPLICATE_ATTRIB(y, original);
    UNPROTECT(3);
    return y;
}

// An inert, tagged external pointer survives ordinary serialization and
// follows the temporary class through arithmetic and type conversions.
// Its tag distinguishes an editor from an unrelated S3 class of the same name.
static int editor_tag(SEXP x) {
    return TYPEOF(x) == EXTPTRSXP &&
           R_ExternalPtrTag(x) == Rf_install("rdstore::matrix_editor");
}

SEXP rd_editor_tag(void) {
    return R_MakeExternalPtr(NULL, Rf_install("rdstore::matrix_editor"), R_NilValue);
}

// The stream hook sees even tags hidden in attributes or environments.
// It is local to rdstore and never changes R's own serialization.
SEXP rd_guard(SEXP x, SEXP data) {
    (void)data;
    if (editor_tag(x))
        Rf_error("Remove the tracking class from matrices in environments or attributes");
    return R_NilValue;
}

static int is_editor(SEXP x) {
    if (!Rf_inherits(x, "rdstore_matrix")) return 0;
    SEXP classes = Rf_getAttrib(x, R_ClassSymbol);
    return editor_tag(Rf_getAttrib(classes, Rf_install(".rdstore_editor")));
}

SEXP rd_is_editor(SEXP x) {
    return Rf_ScalarLogical(is_editor(x));
}

// Clone only the list paths containing editors. The ordinary matrix class
// is implicit in its dimensions. Preserve the caller's class and aliases.
SEXP rd_plain(SEXP x) {
    if (is_editor(x)) {
        SEXP y = PROTECT(Rf_shallow_duplicate(x));
        Rf_setAttrib(y, R_ClassSymbol, R_NilValue);
        UNPROTECT(1);
        return y;
    }
    if (TYPEOF(x) != VECSXP || ALTREP(x) || Rf_isS4(x)) return x;
    R_CheckStack();
    PROTECT_INDEX index;
    SEXP copy;
    PROTECT_WITH_INDEX(copy = x, &index);
    for (R_xlen_t i = 0; i < XLENGTH(x); i++) {
        SEXP item = VECTOR_ELT(x, i);
        SEXP child = PROTECT(rd_plain(item));
        if (child != item) {
            if (copy == x) REPROTECT(copy = Rf_shallow_duplicate(x), index);
            SET_VECTOR_ELT(copy, i, child);
        }
        UNPROTECT(1);
    }
    UNPROTECT(1);
    return copy;
}

void rd_array_init(DllInfo *dll) {
    cls = R_make_altreal_class("rdstore_array", "rdstore", dll);
    R_set_altrep_Length_method(cls, array_length);
    R_set_altrep_Duplicate_method(cls, array_copy);
    R_set_altreal_Elt_method(cls, array_elt);
    R_set_altreal_Get_region_method(cls, array_region);
    R_set_altvec_Dataptr_method(cls, array_ptr);
    R_set_altvec_Dataptr_or_null_method(cls, array_ptr_or_null);
}
#endif
