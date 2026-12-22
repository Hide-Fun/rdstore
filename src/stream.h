#ifndef RDSTORE_STREAM_H
#define RDSTORE_STREAM_H

#define R_NO_REMAP
#include <R.h>
#include <Rinternals.h>

enum { BLOCK = 1048576, LARGE = 32768 };

typedef void (*Emit)(void *data, const unsigned char *bytes, int n);
typedef const unsigned char *(*Fetch)(void *data, int *n);

void rd_serialize(SEXP x, void *data, Emit emit);
SEXP rd_unserialize(void *data, Fetch fetch);

#ifdef RDSTORE_NATIVE
SEXP rd_process(SEXP x, SEXP ids, SEXP path, SEXP threads);
#endif
#endif
