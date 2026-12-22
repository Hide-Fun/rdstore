#ifdef RDSTORE_NATIVE
#include "stream.h"
#include "worker.h"
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

enum { MAX_WORKERS = 8 };

typedef struct {
    Worker worker;
    R_xlen_t position; // One-based index of pending write or last scheduled read.
} Slot;

typedef struct {
    SEXP x, ids;
    const char *path;
    int dir, threads, cursor;
    Slot slots[MAX_WORKERS], small, *previous;
    Slot *window[MAX_WORKERS];
    R_xlen_t i, scheduled;
    double count, added, reused;
    PROTECT_INDEX index;
} Store;

static void cleanup(void *data) {
    Store *s = data;
    for (int i = 0; i < MAX_WORKERS; i++) free_worker(&s->slots[i].worker);
    free_worker(&s->small.worker);
    if (s->dir >= 0) close(s->dir);
}

static void check(Slot *slot) {
    const char *error = wait_for_block(&slot->worker);
    if (error) Rf_error("%s %s", error, slot->worker.block.key);
}

// Only the main thread constructs the index, always in serialization order.
static void finish_write(Store *s, Slot *slot) {
    if (!slot->position) return;
    check(slot);
    Block *b = &slot->worker.block;
    SET_STRING_ELT(s->ids, slot->position - 1, Rf_mkChar(b->key));
    if (b->added) {
        s->count++;
        s->added += b->added;
    } else {
        s->reused += b->size;
    }
    slot->position = 0;
}

static void emit(void *data, const unsigned char *bytes, int n) {
    Store *s = data;
    if (s->i == XLENGTH(s->ids)) {
        if (s->i > R_XLEN_T_MAX / 2) Rf_error("Too many blocks");
        REPROTECT(s->ids = Rf_xlengthgets(s->ids, 2 * s->i), s->index);
    }

    // Workers only read the raw input. A matching pending block can be
    // reused once its publication succeeds, including for repeated metadata.
    Slot *prev = n < LARGE ? &s->small : s->previous;
    if (prev && prev->worker.block.size == (size_t)n &&
        !memcmp(prev->worker.block.raw.data, bytes, n)) {
        finish_write(s, prev);
        const char *key = prev->worker.block.key;
        if (faccessat(s->dir, key, F_OK, 0) == 0) {
            SET_STRING_ELT(s->ids, s->i++, Rf_mkChar(key));
            s->reused += n;
            return;
        }
    }
    Slot *slot = &s->small;
    if (n >= LARGE) {
        slot = &s->slots[s->cursor];
        s->cursor = (s->cursor + 1) % s->threads;
        s->previous = slot;
    }
    finish_write(s, slot);
    Block *b = &slot->worker.block;
    if (!reserve_bytes(&b->raw, n)) Rf_error("Out of memory");
    memcpy(b->raw.data, bytes, n);
    b->size = n;
    slot->position = ++s->i;
    submit(&slot->worker, save_block, n >= LARGE && s->threads > 1);
}

// Never evict bytes still needed in the read-ahead window. Identical IDs
// within that window share one verification and one decoded buffer.
static Slot *schedule(Store *s, R_xlen_t i) {
    const char *key = CHAR(STRING_ELT(s->ids, i));
    if (strlen(key) != 64 || strspn(key, "0123456789abcdef") != 64)
        Rf_error("Invalid block ID");
    Slot *oldest = &s->slots[0];
    int capacity = s->threads == 1 ? 2 : s->threads;
    for (int k = 0; k < capacity; k++) {
        Slot *slot = &s->slots[k];
        if (!strcmp(slot->worker.block.key, key)) {
            slot->position = i + 1;
            return slot;
        }
        if (slot->position < oldest->position) oldest = slot;
    }
    check(oldest);
    memcpy(oldest->worker.block.key, key, 65);
    oldest->position = i + 1;
    submit(&oldest->worker, load_block, s->threads > 1);
    return oldest;
}

static const unsigned char *fetch(void *data, int *n) {
    Store *s = data;
    if (s->i == XLENGTH(s->ids)) Rf_error("Missing block ID");
    while (s->scheduled < XLENGTH(s->ids) && s->scheduled - s->i < s->threads) {
        s->window[s->scheduled % s->threads] = schedule(s, s->scheduled);
        s->scheduled++;
    }
    Slot *slot = s->window[s->i++ % s->threads];
    check(slot);
    *n = (int)slot->worker.block.size;
    return slot->worker.block.raw.data;
}

static SEXP run(void *data) {
    Store *s = data;
    s->dir = open(s->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s->dir < 0) Rf_error("Cannot open block directory %s", s->path);
    for (int i = 0; i < MAX_WORKERS; i++) s->slots[i].worker.codec.dir = s->dir;
    s->small.worker.codec.dir = s->dir;
    if (s->ids != R_NilValue) {
        if (XLENGTH(s->ids) < 4) s->threads = 1;
        SEXP x = PROTECT(rd_unserialize(s, fetch));
        if (s->i != XLENGTH(s->ids)) Rf_error("Trailing blocks");
        UNPROTECT(1);
        return x;
    }
    PROTECT_WITH_INDEX(s->ids = Rf_allocVector(STRSXP, 64), &s->index);
    rd_serialize(s->x, s, emit);
    finish_write(s, &s->small);
    for (int k = 0; k < s->threads; k++) finish_write(s, &s->slots[k]);
    const char *names[] = {"ids", "new_blocks", "added_bytes", "reused_raw_bytes", ""};
    SEXP result = PROTECT(Rf_mkNamed(VECSXP, names));
    SET_VECTOR_ELT(result, 0, Rf_xlengthgets(s->ids, s->i));
    SET_VECTOR_ELT(result, 1, Rf_ScalarReal(s->count));
    SET_VECTOR_ELT(result, 2, Rf_ScalarReal(s->added));
    SET_VECTOR_ELT(result, 3, Rf_ScalarReal(s->reused));
    UNPROTECT(2);
    return result;
}

SEXP rd_process(SEXP x, SEXP ids, SEXP path, SEXP threads) {
    if (XLENGTH(path) != 1 || STRING_ELT(path, 0) == NA_STRING)
        Rf_error("Invalid block directory");
    if (ids != R_NilValue && TYPEOF(ids) != STRSXP) Rf_error("Invalid block IDs");
    int count = Rf_asInteger(threads);
    if (count < 1 || count > MAX_WORKERS) Rf_error("Invalid worker count");
    Store s = {.x = x, .ids = ids, .path = Rf_translateChar(STRING_ELT(path, 0)),
               .dir = -1, .threads = count};
    return R_ExecWithCleanup(run, &s, cleanup, &s);
}
#endif
