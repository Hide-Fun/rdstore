#ifndef RDSTORE_IPC_H
#define RDSTORE_IPC_H

#include "stream.h"

// Private to a matched client and worker. Keep in sync with rust/main.rs.
// Two packets let R consume or fill one while Rust processes the other.
enum { RD_PROTOCOL = 2, RD_BATCH = 16 };
typedef struct {
    size_t position, raw, added;
    char key[65];
} RustBlock;

typedef struct {
    size_t version, packet_size, workers, length, file_mask, count, used, done, finished;
    char error[128];
    unsigned char keys[2 * RD_BATCH][64];
    size_t positions[RD_BATCH], sizes[RD_BATCH];
    RustBlock results[2 * RD_BATCH];
    unsigned char bytes[2 * BLOCK];
} Packet;

typedef struct Session Session;
typedef struct {
    Session *session;
    Packet *packet, *pending;
    int dir, active;
} RustJob;

void rd_job_start(RustJob *job, int dir, int threads, size_t length);
void rd_job_send(RustJob *job, unsigned char command);
Packet *rd_job_wait(RustJob *job);
void rd_job_end(RustJob *job);

#endif
