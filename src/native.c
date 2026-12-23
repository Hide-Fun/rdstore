#ifdef RDSTORE_NATIVE
#include "stream.h"
#include "worker.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#ifdef RDSTORE_RUST
typedef struct RustWriter RustWriter;
// Mirrors writer::Completion. Position zero means no completed block.
typedef struct {
    size_t position, raw, added;
    char key[65];
} RustBlock;
const char *rd_writer_new(int dir, int workers, RustWriter **writer);
const char *rd_writer_available(RustWriter *writer, const unsigned char keys[][64],
                                size_t count, int *ready);
const char *rd_writer_next(RustWriter *writer, size_t position, const unsigned char *bytes,
                           size_t n, RustBlock *result);
const char *rd_writer_drop(RustWriter *writer);
#endif

enum {
    MAX_WORKERS = 8,
    MIN_IDS = 64,
    CHECK_WORKERS = 4, // More parallel metadata lookups can increase latency.
    PROBE = 8,
    HISTORY = 3
};

typedef struct {
    Worker worker;
    R_xlen_t position[BATCH]; // One-based v1 positions, including a partial request.
} Slot;

typedef struct {
    Slot *slot;
    Block *block;
} Previous;

typedef struct {
    Block block;
    R_xlen_t last;
} Verified;

struct Store {
    SEXP x, ids, cache;
    const char *path;
    int dir, threads, cursor, content;
    Slot slots[MAX_WORKERS];
    R_xlen_t i, scheduled;
    // Writer state.
    int rust;
#ifdef RDSTORE_RUST
    RustWriter *writer;
    const char *cleanup_error;
#endif
    Previous previous[2];
    Block repeated[2];
    int buffered;
    double count, added, reused;
    PROTECT_INDEX index;
    // Reader state.
    Slot *window[MAX_WORKERS];
    Verified recent[HISTORY];
    int batch_reads;
    Block partner;
    R_xlen_t partner_at;
};

static int regular_file(int dir, const char *key) {
    struct stat info;
    return fstatat(dir, key, &info, 0) == 0 && S_ISREG(info.st_mode);
}

// Reuse idle write buffers for batches of fixed-width names. The workers
// receive copied bytes only. A missing block is an ordinary cache miss.
static const char *check_keys(Codec *c, Block *b) {
    for (size_t offset = 0; offset < b->size; offset += sizeof(b->key)) {
        if (!regular_file(c->dir, (const char *)b->raw.data + offset))
            return "Unavailable cached block";
    }
    return NULL;
}

int rd_available(Store *s, SEXP keys) {
    int n = LENGTH(keys);
#ifdef RDSTORE_RUST
    if (s->writer && n) {
        // A cache entry is bounded by the payload budget. Only copy keys,
        // never R pointers, and finish the check before serialization starts.
        unsigned char (*ids)[64] = (unsigned char (*)[64])R_alloc(n, 64);
        size_t count = 0;
        SEXP last = R_NilValue;
        for (int i = 0; i < n; i++) {
            SEXP id = STRING_ELT(keys, i);
            if (id == last) continue;
            last = id;
            if (LENGTH(id) != 64) return 0;
            memcpy(ids[count++], CHAR(id), 64);
        }
        int ready;
        const char *error = rd_writer_available(s->writer, ids, count, &ready);
        if (error) Rf_error("%s", error);
        return ready;
    }
#endif
    int workers = n < MIN_IDS ? 1 : s->threads;
    if (workers > CHECK_WORKERS) workers = CHECK_WORKERS;
    SEXP last = R_NilValue;
    for (int k = 0; k < workers; k++) {
        int start = n * k / workers;
        int end = n * (k + 1) / workers;
        Block *b = &s->slots[k].worker.blocks[0];
        if (workers > 1 && !reserve_bytes(&b->raw, (end - start) * sizeof(b->key)))
            Rf_error("Out of memory");
        b->size = 0;
        for (int i = start; i < end; i++) {
            SEXP id = STRING_ELT(keys, i);
            if (id == last) continue;
            last = id;
            const char *key = CHAR(id);
            if (strlen(key) != 64 || strspn(key, "0123456789abcdef") != 64) return 0;
            if (workers == 1) {
                if (!regular_file(s->dir, key)) return 0;
            } else {
                memcpy(b->raw.data + b->size, key, sizeof(b->key));
                b->size += sizeof(b->key);
            }
        }
    }
    if (workers == 1) return 1;
    for (int k = 0; k < workers; k++) {
        Worker *w = &s->slots[k].worker;
        if (w->blocks[0].size) submit(w, check_keys, 1, 1);
    }
    int ready = 1;
    for (int k = 0; k < workers; k++) {
        Worker *w = &s->slots[k].worker;
        if (w->blocks[0].size && wait_for_block(w)) ready = 0;
    }
    return ready;
}

static void cleanup(void *data) {
    Store *s = data;
#ifdef RDSTORE_RUST
    // Join even on R errors or interrupts, before closing the borrowed fd.
    if (s->writer) s->cleanup_error = rd_writer_drop(s->writer);
#endif
    for (int i = 0; i < MAX_WORKERS; i++) free_worker(&s->slots[i].worker);
    for (int i = 0; i < HISTORY; i++) free(s->recent[i].block.raw.data);
    for (int i = 0; i < 2; i++) free(s->repeated[i].raw.data);
    free(s->partner.raw.data);
    if (s->dir >= 0) close(s->dir);
}

static void check(Slot *slot) {
    Worker *w = &slot->worker;
    const char *error = wait_for_block(w);
    if (error) Rf_error("%s %s", error, w->blocks[w->failed].key);
}

// Only the main thread constructs the index, always in serialization order.
static void record_block(Store *s, R_xlen_t position, const char *key, size_t raw, size_t added) {
    SET_STRING_ELT(s->ids, position - 1, Rf_mkChar(key));
    if (added) {
        s->count++;
        s->added += added;
    } else {
        s->reused += raw;
    }
}

#ifdef RDSTORE_RUST
// A push can complete an earlier write. Drain by passing position zero.
// No R API calls run inside a Rust frame.
static int rust_block(Store *s, size_t position, const unsigned char *bytes, size_t n) {
    RustBlock b = {0};
    const char *error = rd_writer_next(s->writer, position, bytes, n, &b);
    if (error) {
        if (b.key[0]) Rf_error("%s %s", error, b.key);
        Rf_error("%s", error);
    }
    if (!b.position) return 0;
    if (b.position > (size_t)s->i) Rf_error("Invalid Rust block position");
    record_block(s, b.position, b.key, b.raw, b.added);
    return 1;
}
#endif

static void finish_write(Store *s, Slot *slot) {
    if (!slot->position[0]) return;
    check(slot);
    for (int j = 0; j < slot->worker.count; j++) {
        Block *b = &slot->worker.blocks[j];
        record_block(s, slot->position[j], b->key, b->size, b->added);
        slot->position[j] = 0;
    }
}

static void dispatch_write(Store *s, int parallel) {
    if (!s->buffered) return;
    Slot *slot = &s->slots[s->cursor];
    submit(&slot->worker, save_block, s->buffered, parallel && s->threads > 1);
    s->cursor = (s->cursor + 1) % s->threads;
    s->buffered = 0;
}

static void emit(void *data, const unsigned char *bytes, int n, SEXP key) {
    Store *s = data;
    if (s->i == XLENGTH(s->ids)) {
        if (s->i > R_XLEN_T_MAX / 2) Rf_error("Too many blocks");
        REPROTECT(s->ids = Rf_xlengthgets(s->ids, 2 * s->i), s->index);
    }

    if (key != R_NilValue) {
        SET_STRING_ELT(s->ids, s->i++, key);
        s->reused += n;
        return;
    }
#ifdef RDSTORE_RUST
    if (s->writer) {
        rust_block(s, ++s->i, bytes, n);
        return;
    }
#endif

    // Keep a confirmed repeat in each size class, independently of the
    // rotating slots. A one-off edit must not evict a long run of repeats.
    Previous *prev = &s->previous[n >= LARGE];
    Block *cached = &s->repeated[n >= LARGE];
    const char *saved = NULL;
    if (cached->size == (size_t)n && !memcmp(cached->raw.data, bytes, n)) {
        if (prev->slot == &s->slots[s->cursor]) dispatch_write(s, 1);
        saved = cached->key;
    } else if (prev->block && prev->block->size == (size_t)n &&
               !memcmp(prev->block->raw.data, bytes, n)) {
        // Start any pending partner before waiting for publication.
        dispatch_write(s, 1);
        finish_write(s, prev->slot);
        saved = prev->block->key;
        if (n <= PAIR_LIMIT) {
            if (!reserve_bytes(&cached->raw, n)) Rf_error("Out of memory");
            memcpy(cached->raw.data, bytes, n);
            memcpy(cached->key, saved, sizeof(cached->key));
            cached->size = n;
        }
    }
    if (saved && faccessat(s->dir, saved, F_OK, 0) == 0) {
        SET_STRING_ELT(s->ids, s->i++, Rf_mkChar(saved));
        s->reused += n;
        return;
    }

    // Fill idle workers before pairing small blocks. Keep a lone view
    // synchronous by waiting until a second input actually arrives.
    if (n > PAIR_LIMIT || (s->threads > 1 && s->i <= s->threads))
        dispatch_write(s, 1);
    Slot *slot = &s->slots[s->cursor];
    if (!s->buffered) {
        finish_write(s, slot);
        for (int k = 0; k < 2; k++) {
            if (s->previous[k].slot == slot) s->previous[k] = (Previous){0};
        }
    }
    Block *b = &slot->worker.blocks[s->buffered];
    if (!reserve_bytes(&b->raw, n)) Rf_error("Out of memory");
    memcpy(b->raw.data, bytes, n);
    b->size = n;
    *prev = (Previous){slot, b};
    slot->position[s->buffered++] = ++s->i;
    if (n > PAIR_LIMIT || s->buffered == BATCH) dispatch_write(s, 1);
}

static const char *block_id(Store *s, R_xlen_t i) {
    const char *key = CHAR(STRING_ELT(s->ids, i));
    if (strlen(key) != 64 || strspn(key, "0123456789abcdef") != 64)
        Rf_error("Invalid block ID");
    return key;
}

// Ordinary single-block requests, also used to sample long streams.
static Slot *schedule_one(Store *s, R_xlen_t i) {
    const char *key = block_id(s, i);
    Slot *oldest = &s->slots[0];
    int capacity = s->threads == 1 ? 2 : s->threads;
    for (int k = 0; k < capacity; k++) {
        Slot *slot = &s->slots[k];
        if (!strcmp(slot->worker.blocks[0].key, key)) {
            slot->position[0] = i + 1;
            return slot;
        }
        if (slot->position[0] < oldest->position[0]) oldest = slot;
    }
    check(oldest);
    memcpy(oldest->worker.blocks[0].key, key, 65);
    oldest->position[0] = i + 1;
    submit(&oldest->worker, load_block, 1, s->threads > 1);
    return oldest;
}

// Skip recent repeats without occupying a worker. The decoder retains
// exactly enough verified blocks to resolve these positions, including runs.
static void refill(Store *s, Slot *slot) {
    int count = 0;
    slot->position[0] = 0;
    while (count < BATCH && s->scheduled < XLENGTH(s->ids)) {
        R_xlen_t i = s->scheduled++;
        if (!(i % 1024)) R_CheckUserInterrupt();
        SEXP id = STRING_ELT(s->ids, i);
        int duplicate = 0;
        for (int j = 1; j <= HISTORY && i - j >= PROBE - s->threads; j++) {
            if (id == STRING_ELT(s->ids, i - j)) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) continue;
        memcpy(slot->worker.blocks[count].key, block_id(s, i), 65);
        slot->position[count++] = i + 1;
    }
    if (count) submit(&slot->worker, load_small, count, 1);
}

static void swap_blocks(Block *a, Block *b) {
    Block tmp = *a;
    *a = *b;
    *b = tmp;
}

static Block *next_small(Store *s) {
    if (s->i == PROBE) {
        // The probe has finished. Its single-block window retains at least
        // the last min(threads, HISTORY) positions needed across the switch.
        for (int k = 0; k < s->threads; k++) {
            Slot *slot = &s->slots[k];
            R_xlen_t at = slot->position[0];
            if (at > PROBE - HISTORY) {
                Verified *item = &s->recent[PROBE - at];
                swap_blocks(&item->block, &slot->worker.blocks[0]);
                item->last = at;
            }
            refill(s, slot);
        }
    }
    Slot *slot = &s->slots[s->cursor];
    Verified *oldest = &s->recent[0];
    R_xlen_t next = s->partner_at ? s->partner_at : slot->position[0];
    if (next != s->i + 1) {
        const char *key = CHAR(STRING_ELT(s->ids, s->i));
        for (int k = 0; k < HISTORY; k++) {
            Verified *item = &s->recent[k];
            if (item->last && !strcmp(item->block.key, key)) {
                item->last = s->i + 1;
                return &item->block;
            }
        }
        Rf_error("Missing verified block");
    }

    if (!s->partner_at) check(slot);
    Block *b = s->partner_at ? &s->partner : &slot->worker.blocks[0];
    if (!b->size) return NULL;
    for (int k = 1; k < HISTORY; k++)
        if (s->recent[k].last < oldest->last) oldest = &s->recent[k];
    // Transfer ownership, so a worker can refill while R consumes the bytes.
    swap_blocks(&oldest->block, b);
    oldest->last = s->i + 1;
    if (s->partner_at) {
        s->partner_at = 0;
    } else {
        // Release both buffers at once, including the second result that
        // R will request after consuming this block and any intervening IDs.
        if (slot->worker.count == 2) {
            swap_blocks(&s->partner, &slot->worker.blocks[1]);
            s->partner_at = slot->position[1];
        }
        refill(s, slot);
        s->cursor = (s->cursor + 1) % s->threads;
    }
    return &oldest->block;
}

static const unsigned char *fetch(void *data, int *n) {
    Store *s = data;
    if (s->i == XLENGTH(s->ids)) Rf_error("Missing block ID");
    if (s->batch_reads && s->i >= PROBE) {
        Block *b = next_small(s);
        if (b) {
            s->i++;
            *n = (int)b->size;
            return b->raw.data;
        }
        // v1 indexes omit lengths. A later oversized request must be retried
        // alone. Discard speculative keys before resuming at this exact ID.
        for (int k = 0; k < s->threads; k++) {
            Slot *slot = &s->slots[k];
            check(slot);
            slot->worker.blocks[0].key[0] = 0;
            slot->position[0] = 0;
        }
        s->scheduled = s->i;
        s->batch_reads = 0;
    }
    R_xlen_t stop = s->batch_reads ? PROBE : XLENGTH(s->ids);
    while (s->scheduled < stop && s->scheduled - s->i < s->threads) {
        s->window[s->scheduled % s->threads] = schedule_one(s, s->scheduled);
        s->scheduled++;
    }
    Slot *slot = s->window[s->i++ % s->threads];
    check(slot);
    Block *b = &slot->worker.blocks[0];
    if (b->size > PAIR_LIMIT) s->batch_reads = 0;
    *n = (int)b->size;
    return b->raw.data;
}

static SEXP run(void *data) {
    Store *s = data;
    s->dir = open(s->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s->dir < 0) Rf_error("Cannot open block directory %s", s->path);
    for (int i = 0; i < MAX_WORKERS; i++) s->slots[i].worker.codec.dir = s->dir;
    if (s->ids != R_NilValue) {
        if (XLENGTH(s->ids) < 4) s->threads = 1;
        s->batch_reads = s->threads > 1 && XLENGTH(s->ids) >= MIN_IDS;
        SEXP x = PROTECT(rd_unserialize(s, fetch));
        if (s->i != XLENGTH(s->ids)) Rf_error("Trailing blocks");
        UNPROTECT(1);
        return x;
    }
#ifdef RDSTORE_RUST
    if (s->rust) {
        const char *error = rd_writer_new(s->dir, s->threads, &s->writer);
        if (error) Rf_error("%s", error);
    }
#endif
    PROTECT_WITH_INDEX(s->ids = Rf_allocVector(STRSXP, 64), &s->index);
    Reuse r = {.content = s->content};
    // Root staged blocks until all workers have supplied their v1 keys.
    r.staged = PROTECT(s->cache == R_NilValue ? R_NilValue : Rf_allocVector(VECSXP, MAX_MIB));
    SEXP proxy = PROTECT(rd_prepare(s->x, s->cache, s, &r));
    for (int i = 0; i < r.count; i++) {
        Leaf *leaf = &r.leaves[i];
        if (s->content) {
            // At most two blocks per 32 KiB, including the short headers
            // between consecutive long strings, plus the ends of the run.
            Cuts *cuts = &leaf->cuts;
            cuts->capacity = leaf->bytes / (LARGE / 2) + 4;
            cuts->offsets = (int *)R_alloc(cuts->capacity + 1, sizeof(int));
        }
        if (TYPEOF(leaf->value) == STRSXP) continue;
        int unit = rd_unit(leaf);
        int n = (leaf->bytes + unit - 1) / unit;
        leaf->parts = Rf_allocVector(VECSXP, n);
        SET_VECTOR_ELT(r.staged, i, leaf->parts);
    }
    rd_serialize(proxy, s, emit, r.count ? &r : NULL, s->content);
#ifdef RDSTORE_RUST
    if (s->writer) {
        while (rust_block(s, 0, NULL, 0)) R_CheckUserInterrupt();
    } else
#endif
    {
        dispatch_write(s, s->i > 1);
        for (int k = 0; k < s->threads; k++) finish_write(s, &s->slots[k]);
    }
    const char *names[] = {"ids", "new_blocks", "added_bytes", "reused_raw_bytes", "cache", ""};
    SEXP result = PROTECT(Rf_mkNamed(VECSXP, names));
    SET_VECTOR_ELT(result, 0, Rf_xlengthgets(s->ids, s->i));
    SET_VECTOR_ELT(result, 4, rd_cache(&r, VECTOR_ELT(result, 0)));
    SET_VECTOR_ELT(result, 1, Rf_ScalarReal(s->count));
    SET_VECTOR_ELT(result, 2, Rf_ScalarReal(s->added));
    SET_VECTOR_ELT(result, 3, Rf_ScalarReal(s->reused));
    UNPROTECT(4);
    return result;
}

SEXP rd_process(SEXP x, SEXP ids, SEXP path, SEXP threads, SEXP cache, int content, int rust) {
    if (TYPEOF(path) != STRSXP || XLENGTH(path) != 1 || STRING_ELT(path, 0) == NA_STRING)
        Rf_error("Invalid block directory");
    if (ids != R_NilValue && TYPEOF(ids) != STRSXP) Rf_error("Invalid block IDs");
    int count = Rf_asInteger(threads);
    if (count < 1 || count > MAX_WORKERS) Rf_error("Invalid worker count");
    Store s = {.x = x, .cache = cache, .content = content, .ids = ids,
               .path = Rf_translateChar(STRING_ELT(path, 0)),
               .dir = -1, .threads = count, .rust = rust};
    SEXP result = PROTECT(R_ExecWithCleanup(run, &s, cleanup, &s));
#ifdef RDSTORE_RUST
    if (s.cleanup_error) Rf_error("%s", s.cleanup_error);
#endif
    UNPROTECT(1);
    return result;
}
#endif
