#ifndef RDSTORE_CODEC_H
#define RDSTORE_CODEC_H

#include <stddef.h>
#include <zstd.h>

enum { PAIR_LIMIT = 64 * 1024 };

typedef struct {
    unsigned char *data;
    size_t capacity;
} Buffer;

typedef struct {
    char key[65];
    Buffer raw;
    size_t size;
    size_t added;
} Block;

typedef struct {
    int dir;
    Buffer compressed;
    ZSTD_CCtx *encoder;
    ZSTD_DCtx *decoder;
} Codec;

int reserve_bytes(Buffer *buf, size_t n);
void free_codec(Codec *c);
const char *save_block(Codec *c, Block *b);
const char *load_block(Codec *c, Block *b);
const char *load_small(Codec *c, Block *b);

#endif
