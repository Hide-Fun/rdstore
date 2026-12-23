#ifndef RDSTORE_HELPER
#include "stream.h"
#endif

#if defined(RDSTORE_NATIVE) || defined(__APPLE__)
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *collision(int dir, const char *name) {
    struct stat info;
    if (errno == EEXIST && fstatat(dir, name, &info, 0) == 0 && S_ISREG(info.st_mode))
        return NULL;
    return "Cannot publish";
}

// Return 1 if the temporary name was moved, 0 if it was linked, -1 on
// failure. Plain rename could overwrite a competing writer's snapshot.
static int install_file(int dir, const char *tmp, const char *name) {
#if defined(__APPLE__) && defined(RENAME_EXCL)
    if (renameatx_np(dir, tmp, dir, name, RENAME_EXCL) == 0) return 1;
    if (errno != ENOTSUP && errno != EINVAL && errno != ENOSYS) return -1;
#endif
    return linkat(dir, tmp, dir, name, 0);
}

// Called by block workers too. No R API calls while a file is open.
const char *rd_publish(int dir, const char *name, const unsigned char *data,
                       size_t n, int *created) {
    *created = 0;
    const int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
    // An empty policy marker is complete as soon as it exists.
    if (!n) {
        int fd = openat(dir, name, flags, 0666);
        if (fd < 0) return collision(dir, name);
        if (close(fd) != 0) return "Incomplete write";
        *created = 1;
        return NULL;
    }

    char tmp[96];
    int fd = -1;
    for (int k = 0; k < 100; k++) {
        snprintf(tmp, sizeof(tmp), ".rdstore-%ld-%.16s-%d", (long)getpid(), name, k);
        fd = openat(dir, tmp, flags, 0666);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return "Cannot create temporary file";
    size_t pos = 0;
    while (pos < n) {
        size_t left = n - pos;
        ssize_t k = write(fd, data + pos, left > INT_MAX ? INT_MAX : left);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        pos += (size_t)k;
    }
    struct stat info;
    int complete = pos == n && fstat(fd, &info) == 0 && info.st_size == (off_t)n;
    const char *error;
    if (close(fd) != 0 || !complete) {
        error = "Incomplete write";
    } else {
        int result = install_file(dir, tmp, name);
        *created = result >= 0;
        if (result > 0) return NULL;
        error = result < 0 ? collision(dir, name) : NULL;
    }
    if (unlinkat(dir, tmp, 0) != 0) return "Cannot remove temporary file";
    return error;
}

#ifndef RDSTORE_HELPER
SEXP publish_file(SEXP parent, SEXP name, SEXP bytes) {
    if (!Rf_isString(parent) || XLENGTH(parent) != 1 || STRING_ELT(parent, 0) == NA_STRING ||
        !Rf_isString(name) || XLENGTH(name) != 1 || STRING_ELT(name, 0) == NA_STRING ||
        TYPEOF(bytes) != RAWSXP) Rf_error("Invalid publication arguments");
    const char *path = Rf_translateChar(STRING_ELT(parent, 0));
    const char *file = Rf_translateChar(STRING_ELT(name, 0));
    if (!*file || strchr(file, '/')) Rf_error("Invalid file name");
    const unsigned char *data = RAW_RO(bytes);
    size_t n = XLENGTH(bytes);
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return R_NilValue;
    int created;
    const char *error = rd_publish(dir, file, data, n, &created);
    close(dir);
    if (error) Rf_error("%s %s/%s", error, path, file);
    return Rf_ScalarLogical(created);
}
#endif
#else
// Return NULL to let R use its portable hard-link implementation.
SEXP publish_file(SEXP parent, SEXP name, SEXP bytes) {
    return R_NilValue;
}
#endif
