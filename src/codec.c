#ifdef RDSTORE_NATIVE
#include "codec.h"
#include "hash.h"
#include "stream.h"
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int reserve_bytes(Buffer *buf, size_t n) {
    if (n <= buf->capacity) return 1;
    void *p = realloc(buf->data, n);
    if (!p) return 0;
    buf->data = p;
    buf->capacity = n;
    return 1;
}

void free_codec(Codec *c) {
    free(c->compressed.data);
    ZSTD_freeCCtx(c->encoder);
    ZSTD_freeDCtx(c->decoder);
}

// Write a private temporary file in blocks/, then atomically publish without
// replacing an existing block. Never leave an open file on an error path.
static const char *publish(int dir, Block *b, unsigned char *data, size_t n) {
    char tmp[96];
    int fd = -1;
    for (int k = 0; k < 100; k++) {
        snprintf(tmp, sizeof(tmp), ".rdstore-%ld-%.16s-%d", (long)getpid(), b->key, k);
        fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return "Cannot create temporary block";
    size_t pos = 0;
    while (pos < n) {
        ssize_t k = write(fd, data + pos, n - pos);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        pos += (size_t)k;
    }
    struct stat info;
    int complete = pos == n && fstat(fd, &info) == 0 && info.st_size == (off_t)n;
    const char *error = NULL;
    if (close(fd) != 0 || !complete) {
        error = "Incomplete write";
    } else if (linkat(dir, tmp, dir, b->key, 0) == 0) {
        b->added = n;
    } else if (errno != EEXIST || fstatat(dir, b->key, &info, 0) != 0 ||
               !S_ISREG(info.st_mode)) {
        error = "Cannot publish block";
    }
    if (unlinkat(dir, tmp, 0) != 0) return "Cannot remove temporary block";
    return error;
}

const char *save_block(Codec *c, Block *b) {
    struct stat info;
    b->added = 0;
    rd_key(b->raw.data, b->size, b->key);
    if (fstatat(c->dir, b->key, &info, 0) == 0)
        return S_ISREG(info.st_mode) ? NULL : "Invalid block file";
    if (errno != ENOENT) return "Cannot inspect block";
    if (!c->encoder) c->encoder = ZSTD_createCCtx();
    size_t bound = ZSTD_compressBound(b->size);
    if (!c->encoder || !reserve_bytes(&c->compressed, bound)) return "Out of memory";
    // Match the default level used by R for memCompress(..., "zstd").
    size_t n = ZSTD_compressCCtx(c->encoder, c->compressed.data, bound,
                                 b->raw.data, b->size, 3);
    if (ZSTD_isError(n)) return "Cannot compress block";
    return publish(c->dir, b, c->compressed.data, n);
}

// A zero result size defers an unexpected large frame to the single-block
// reader. No unverified bytes from a deferred frame are handed to R.
static const char *load(Codec *c, Block *b, size_t limit) {
    b->size = 0;
    int fd = openat(c->dir, b->key, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat info;
    if (fd < 0) return "Missing or oversized block";
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size <= 0 || info.st_size > 2 * BLOCK) {
        close(fd);
        return "Missing or oversized block";
    }
    size_t n = (size_t)info.st_size;
    if (limit < BLOCK && n > ZSTD_compressBound(limit)) {
        close(fd);
        return NULL;
    }
    if (!reserve_bytes(&c->compressed, n)) {
        close(fd);
        return "Out of memory";
    }
    size_t pos = 0;
    while (pos < n) {
        ssize_t k = read(fd, c->compressed.data + pos, n - pos);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        pos += (size_t)k;
    }
    if (close(fd) != 0 || pos != n) return "Incomplete read";

    // Limit expansion before allocating, even if the frame size is unknown.
    unsigned long long size = ZSTD_getFrameContentSize(c->compressed.data, n);
    if (size == ZSTD_CONTENTSIZE_UNKNOWN) size = BLOCK;
    if (!size || size > BLOCK) return "Invalid block";
    if (size > limit) return NULL;
    if (!c->decoder) c->decoder = ZSTD_createDCtx();
    if (!c->decoder || !reserve_bytes(&b->raw, size)) return "Out of memory";
    size_t len = ZSTD_decompressDCtx(c->decoder, b->raw.data, size, c->compressed.data, n);
    if (ZSTD_isError(len) || !len) return "Invalid block";
    char actual[65];
    rd_key(b->raw.data, len, actual);
    if (strcmp(actual, b->key) != 0) return "Corrupt block";
    b->size = len;
    return NULL;
}

const char *load_block(Codec *c, Block *b) {
    return load(c, b, BLOCK);
}

const char *load_small(Codec *c, Block *b) {
    return load(c, b, PAIR_LIMIT);
}
#endif
