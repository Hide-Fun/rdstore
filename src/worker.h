#ifndef RDSTORE_WORKER_H
#define RDSTORE_WORKER_H

#include "codec.h"
#include <pthread.h>

typedef const char *(*Work)(Codec *, Block *);

typedef struct {
    Codec codec;
    Block block;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int started, stop;
    Work work;
    const char *error;
} Worker;

void submit(Worker *w, Work work, int parallel);
const char *wait_for_block(Worker *w);
void free_worker(Worker *w);

#endif
