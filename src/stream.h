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

// Positions are in the complete stream, including reused blocks.
typedef struct {
    SEXP value, marker, entry, parts;
    R_xlen_t start;
    int bytes, head, body, tail;
    int seen; // Integer payload position, starting at -8 for its XDR header.
    unsigned char header[8];
} Leaf;

// Integer payloads stay in the v1 metadata stream. Only complete interior
// 32 KiB blocks can reuse keys. Doubles use the separate 1 MiB block run.
static inline int rd_unit(const Leaf *leaf) {
    return TYPEOF(leaf->value) == INTSXP ? LARGE : BLOCK;
}

enum { DEFAULT_MIB = 64, MAX_MIB = 256, MAX_DEPTH = 32 };
typedef struct {
    Leaf *leaves, *capture;
    int count, next, remaining;
} Reuse;

#ifdef RDSTORE_EXPERIMENTAL_ALTREP
SEXP rd_editor_tag(void);
SEXP rd_is_editor(SEXP x);
SEXP rd_guard(SEXP x, SEXP data);
void rd_array_init(DllInfo *dll);
int rd_chunked(SEXP x);
SEXP rd_array(SEXP x);
SEXP rd_plain(SEXP x);
SEXP rd_replace(SEXP x, SEXP index, SEXP value);
const double *rd_at(SEXP x, R_xlen_t i);
#else
#define rd_guard NULL
static inline int rd_chunked(SEXP x) { (void)x; return 0; }
static inline const double *rd_at(SEXP x, R_xlen_t i) { return REAL_RO(x) + i; }
#endif

void rd_serialize(SEXP x, void *data, Emit emit, Reuse *reuse);
SEXP rd_unserialize(void *data, Fetch fetch);

#ifdef RDSTORE_NATIVE
typedef struct Store Store;
int rd_available(Store *s, SEXP keys);
SEXP rd_prepare(SEXP x, SEXP cache, Store *store, Reuse *r);
SEXP rd_cache(Reuse *r, SEXP ids);
SEXP rd_process(SEXP x, SEXP ids, SEXP path, SEXP threads, SEXP cache);
#endif
#endif
