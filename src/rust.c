#include "stream.h"

#ifdef RDSTORE_RUST
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Use the host's POSIX flags, stat and sigset_t. These helpers may run
// on workers and must never call R. Rust owns every returned fd.
int rd_reader_openat(int dir, const char *path) {
    if (dir < 0) return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return openat(dir, path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}

int rd_worker_mask_interrupts(void) {
    sigset_t interrupts;
    sigemptyset(&interrupts);
    sigaddset(&interrupts, SIGINT);
    return pthread_sigmask(SIG_BLOCK, &interrupts, NULL);
}

int rd_block_status(int dir, const char *name) {
    struct stat info;
    if (fstatat(dir, name, &info, 0) == 0) return S_ISREG(info.st_mode) ? 1 : -1;
    return errno == ENOENT ? 0 : -2;
}

typedef struct RustReader RustReader;
const char *rd_reader_new(const char *path, size_t blocks, int workers,
                          RustReader **reader, size_t *requested);
const char *rd_reader_next(RustReader *reader, const unsigned char keys[][64],
                           size_t count, size_t *requested,
                           const unsigned char **bytes, int *size);
const char *rd_reader_drop(RustReader *reader);

typedef struct {
    RustReader *reader;
    const char *path, *cleanup_error;
    SEXP ids;
    R_xlen_t length, queued, consumed;
    size_t requested;
    int workers;
} RustStream;

// R may allocate, interrupt or longjmp while extracting an ID or restoring
// an object. No Rust frame is active during any such R API call.
static const unsigned char *next_block(void *data, int *size) {
    RustStream *s = data;
    if (s->consumed == s->length) Rf_error("Missing block ID");
    unsigned char keys[16][64];
    if (s->requested > 16) Rf_error("Invalid Rust read window");
    size_t n = 0;
    while (n < s->requested && s->queued < s->length) {
        SEXP key = STRING_ELT(s->ids, s->queued++);
        if (LENGTH(key) != 64) Rf_error("Invalid block ID");
        memcpy(keys[n++], CHAR(key), 64);
    }
    const unsigned char *bytes;
    const char *error = rd_reader_next(s->reader, keys, n, &s->requested, &bytes, size);
    if (error) Rf_error("%s %s", error, CHAR(STRING_ELT(s->ids, s->consumed)));
    s->consumed++;
    // rd_unserialize consumes this buffer before requesting another one.
    return bytes;
}

static SEXP restore(void *data) {
    RustStream *s = data;
    const char *error = rd_reader_new(s->path, s->length, s->workers,
                                      &s->reader, &s->requested);
    if (error) Rf_error("%s %s", error, s->path);
    SEXP x = PROTECT(rd_unserialize(s, next_block));
    if (s->consumed != s->length) Rf_error("Trailing blocks");
    UNPROTECT(1);
    return x;
}

static void release_reader(void *data) {
    RustStream *s = data;
    if (s->reader) s->cleanup_error = rd_reader_drop(s->reader);
}

SEXP rust_read(SEXP path, SEXP ids, SEXP threads) {
    if (TYPEOF(path) != STRSXP || XLENGTH(path) != 1 || STRING_ELT(path, 0) == NA_STRING)
        Rf_error("Invalid block directory");
    if (TYPEOF(ids) != STRSXP || !XLENGTH(ids)) Rf_error("Invalid block IDs");
    RustStream s = {.ids = ids, .length = XLENGTH(ids), .workers = Rf_asInteger(threads),
                    .path = Rf_translateChar(STRING_ELT(path, 0))};
    SEXP result = PROTECT(R_ExecWithCleanup(restore, &s, release_reader, &s));
    if (s.cleanup_error) Rf_error("%s", s.cleanup_error);
    UNPROTECT(1);
    return result;
}
#else
SEXP rust_read(SEXP path, SEXP ids, SEXP threads) {
    Rf_error("Rust reader is unavailable. Reinstall rdstore with --configure-args=--enable-rust");
}
#endif
