#include "stream.h"

#ifdef RDSTORE_RUST
#include "ipc.h"
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    RustJob job;
    Packet *ready;
    const char *path;
    SEXP ids;
    R_xlen_t length, queued, consumed;
    size_t at, offset;
    int workers, dir;
} RustStream;

static void request_blocks(RustStream *s) {
    Packet *p = s->job.packet;
    size_t n = 0;
    while (n < 2 * RD_BATCH && s->queued + (R_xlen_t)n < s->length) {
        SEXP key = STRING_ELT(s->ids, s->queued + n);
        if (LENGTH(key) != 64) Rf_error("Invalid block ID");
        memcpy(p->keys[n++], CHAR(key), 64);
    }
    p->count = n;
    rd_job_send(&s->job, 'R');
}

static void refill_reader(RustStream *s) {
    Packet *p = rd_job_wait(&s->job);
    if (p->used > p->count || p->done > RD_BATCH || p->done > (size_t)(s->length - s->consumed) ||
        (!p->done && !p->error[0])) Rf_error("Invalid Rust read response");
    s->queued += p->used;
    s->ready = p;
    s->offset = s->at = 0;
    if (!p->finished) request_blocks(s);
}

// Report an error at its actual position, after any verified prefix.
// R consumes each returned buffer before asking for the next block.
static const unsigned char *next_block(void *data, int *size) {
    RustStream *s = data;
    if (s->consumed == s->length) Rf_error("Missing block ID");
    if (!s->ready || (s->at == s->ready->done && !s->ready->error[0])) refill_reader(s);
    Packet *p = s->ready;
    if (s->at == p->done)
        Rf_error("%s %s", p->error, CHAR(STRING_ELT(s->ids, s->consumed)));
    size_t n = p->sizes[s->at++];
    if (!n || n > BLOCK || n > sizeof(p->bytes) - s->offset)
        Rf_error("Invalid Rust block size");
    const unsigned char *bytes = p->bytes + s->offset;
    s->offset += n;
    s->consumed++;
    *size = (int)n;
    return bytes;
}

static SEXP restore(void *data) {
    RustStream *s = data;
    s->dir = open(s->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s->dir < 0) Rf_error("Cannot open block directory %s", s->path);
    rd_job_start(&s->job, s->dir, s->workers, s->length);
    request_blocks(s);
    SEXP x = PROTECT(rd_unserialize(s, next_block));
    if (s->consumed != s->length) Rf_error("Trailing blocks");
    UNPROTECT(1);
    return x;
}

static void release_reader(void *data) {
    RustStream *s = data;
    rd_job_end(&s->job);
    if (s->dir >= 0) close(s->dir);
}

SEXP rust_read(SEXP path, SEXP ids, SEXP threads) {
    if (TYPEOF(path) != STRSXP || XLENGTH(path) != 1 || STRING_ELT(path, 0) == NA_STRING)
        Rf_error("Invalid block directory");
    if (TYPEOF(ids) != STRSXP || !XLENGTH(ids)) Rf_error("Invalid block IDs");
    RustStream s = {.ids = ids, .length = XLENGTH(ids), .workers = Rf_asInteger(threads),
                    .path = Rf_translateChar(STRING_ELT(path, 0)), .dir = -1};
    return R_ExecWithCleanup(restore, &s, release_reader, &s);
}
#else
SEXP rust_read(SEXP path, SEXP ids, SEXP threads) {
    Rf_error("Rust reader is unavailable. Reinstall rdstore with --configure-args=--enable-rust");
}
#endif
