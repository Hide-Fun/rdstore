#ifdef RDSTORE_NATIVE
// Compile the upstream implementation privately, without exporting BLAKE3
// symbols that might also be provided by another loaded package.
#define BLAKE3_API
#define BLAKE3_PRIVATE
#define BLAKE3_NO_SSE2
#define BLAKE3_NO_SSE41
#define BLAKE3_NO_AVX2
#define BLAKE3_NO_AVX512
#include "blake3/blake3.c"
#include "blake3/blake3_dispatch.c"
#include "blake3/blake3_portable.c"
#if BLAKE3_USE_NEON
#include "blake3/blake3_neon.c"
#endif

#include "hash.h"

void rd_key(const unsigned char *bytes, size_t len, char key[65]) {
    static const char hex[] = "0123456789abcdef";
    blake3_hasher h;
    unsigned char digest[BLAKE3_OUT_LEN];
    blake3_hasher_init(&h);
    blake3_hasher_update(&h, bytes, len);
    blake3_hasher_finalize(&h, digest, sizeof(digest));
    for (size_t i = 0; i < sizeof(digest); i++) {
        key[2 * i] = hex[digest[i] >> 4];
        key[2 * i + 1] = hex[digest[i] & 15];
    }
    key[64] = '\0';
}
#endif
