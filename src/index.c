#include "stream.h"
#include <string.h>

#ifdef RDSTORE_NATIVE
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Validate ASCII bytes directly, without compiling two regular expressions
// per read. The first character of a snapshot ID must be alphanumeric.
SEXP valid_snapshot_id(SEXP id) {
    if (TYPEOF(id) != STRSXP || XLENGTH(id) != 1) return Rf_ScalarLogical(FALSE);
    SEXP name = STRING_ELT(id, 0);
    if (name == NA_STRING) return Rf_ScalarLogical(FALSE);
    int n = LENGTH(name);
    if (n < 1 || n > 100) return Rf_ScalarLogical(FALSE);
    const char *s = CHAR(name);
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            continue;
        if (!i || (c != '_' && c != '.' && c != '-')) return Rf_ScalarLogical(FALSE);
    }
    return Rf_ScalarLogical(TRUE);
}

// Check every key before starting a read, including any trailing IDs.
// This also protects the callback reader, which uses the IDs as file names.
SEXP valid_block_ids(SEXP ids) {
    if (TYPEOF(ids) != STRSXP || !XLENGTH(ids)) return Rf_ScalarLogical(FALSE);
    R_xlen_t count = XLENGTH(ids);
    for (R_xlen_t i = 0; i < count; i++) {
        SEXP id = STRING_ELT(ids, i);
        if (LENGTH(id) != 64 || strspn(CHAR(id), "0123456789abcdef") != 64)
            return Rf_ScalarLogical(FALSE);
    }
    return Rf_ScalarLogical(TRUE);
}

// The package writes uncompressed XDR indexes. For short ones we can
// read the entire file before calling R, avoiding connection setup.
// Leave other encodings, large files and path diagnostics to readRDS().
SEXP index_bytes(SEXP path) {
#ifdef RDSTORE_NATIVE
    if (TYPEOF(path) != STRSXP || XLENGTH(path) != 1 || STRING_ELT(path, 0) == NA_STRING)
        return R_NilValue;
    unsigned char buf[8192];
    int fd = open(Rf_translateChar(STRING_ELT(path, 0)), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return R_NilValue;
    struct stat info;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_size < 2 ||
        info.st_size > (off_t)sizeof(buf)) {
        close(fd);
        return R_NilValue;
    }
    size_t n = (size_t)info.st_size;
    size_t pos = 0;
    while (pos < n) {
        ssize_t k = read(fd, buf + pos, n - pos);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        pos += k;
    }
    if (close(fd) || pos != n) Rf_error("Incomplete index read");
    if (buf[0] != 'X' || buf[1] != '\n') return R_NilValue;
    SEXP bytes = PROTECT(Rf_allocVector(RAWSXP, n));
    memcpy(RAW(bytes), buf, n);
    UNPROTECT(1);
    return bytes;
#else
    return R_NilValue;
#endif
}
