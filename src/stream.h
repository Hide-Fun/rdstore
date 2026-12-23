#ifndef RDSTORE_STREAM_H
#define RDSTORE_STREAM_H

#define R_NO_REMAP
#include <R.h>
#include <Rinternals.h>

enum { BLOCK = 1048576, LARGE = 32768 };

// Bytes are borrowed only for the duration of the call. A cached key
// replaces the raw bytes when the block is unchanged.
typedef void (*Emit)(void *data, const unsigned char *bytes, int n, SEXP key);
typedef const unsigned char *(*Fetch)(void *data, int *n);

// Content blocks may cross the fixed-size pieces of a session cache.
// Record only blocks lying wholly within a single cached payload.
typedef struct {
    R_xlen_t begin, first;
    int *offsets;
    int count, capacity;
    int shift; // Add to a position in an unchanged group to locate its old bytes.
} Cuts;

// Positions are in the complete stream, including reused blocks.
typedef struct {
    SEXP value, marker, entry, parts;
    Cuts cuts;
    R_xlen_t start;
    int width, bytes, head, body, tail;
    int string_keys; // Character groups and v1 blocks have different boundaries.
    int seen; // Small-write payload position, starting at -8 for its XDR header.
    unsigned char header[8];
} Leaf;

// R emits raw, logical and integer data in small writes sharing the v1
// metadata stream. Doubles and complex pairs use the separate large run.
static inline int rd_unit(const Leaf *leaf) {
    return leaf->width <= 4 ? LARGE : BLOCK;
}

// Only ordinary fixed-width vectors reach the cache. Byte access preserves
// NaN payloads and treats each complex value as two consecutive doubles.
static inline const unsigned char *rd_data(const Leaf *leaf) {
    SEXP x = leaf->value;
    // Requesting a data pointer on a base wrapper can copy its entire payload.
    return (const unsigned char *)DATAPTR_RO(ALTREP(x) ? R_altrep_data1(x) : x);
}

enum { DEFAULT_MIB = 64, MAX_MIB = 256, MAX_DEPTH = 32 };
typedef struct {
    Leaf *leaves, *capture;
    int count, next, remaining, content;
    SEXP staged;
    int string_prefix;
} Reuse;

typedef struct {
    Emit emit;
    void *data;
    Reuse *reuse;
    SEXP holder;
    unsigned char *buffer;
    int size, capacity, large, current, pending, shift;
    R_xlen_t total, blocks, known;
    Leaf *match;
} Chunker;

int rd_group_bytes(SEXP group);
void rd_append(Chunker *c, const unsigned char *p, int n, int large, Leaf *match);
void rd_finish(Chunker *c);
void rd_serialize(SEXP x, void *data, Emit emit, Reuse *reuse, int content);
SEXP rd_unserialize(void *data, Fetch fetch);
SEXP rust_read(SEXP path, SEXP ids, SEXP threads);
SEXP rust_setup(SEXP path, SEXP tmp);
int rd_rust_ready(void);
SEXP index_bytes(SEXP path);
SEXP valid_snapshot_id(SEXP id);
SEXP valid_block_ids(SEXP ids);
SEXP publish_file(SEXP parent, SEXP name, SEXP bytes);

#if defined(RDSTORE_NATIVE) || defined(__APPLE__)
const char *rd_publish(int dir, const char *name, const unsigned char *data,
                       size_t n, int *created);
#endif

#ifdef RDSTORE_NATIVE
typedef struct Store Store;
int rd_available(Store *s, SEXP keys);
int rd_strings(Leaf *leaf, SEXP x, SEXP cache, Store *store, Reuse *r);
SEXP rd_prepare(SEXP x, SEXP cache, Store *store, Reuse *r);
SEXP rd_cache(Reuse *r, SEXP ids);
SEXP rd_process(SEXP x, SEXP ids, SEXP path, SEXP threads, SEXP cache, int content, int rust);
#endif
#endif
