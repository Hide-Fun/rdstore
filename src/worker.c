#ifdef RDSTORE_NATIVE
#include "worker.h"
#include <signal.h>
#include <stdlib.h>

// One outstanding block per worker. Only the calling thread touches R.
// Completion is signalled by clearing work under the lock.
static void *worker_loop(void *data) {
    Worker *w = data;
    sigset_t interrupts;
    sigemptyset(&interrupts);
    sigaddset(&interrupts, SIGINT);
    pthread_sigmask(SIG_BLOCK, &interrupts, NULL);
    pthread_mutex_lock(&w->lock);
    for (;;) {
        while (!w->work && !w->stop) pthread_cond_wait(&w->changed, &w->lock);
        if (w->stop) break;
        w->error = w->work(&w->codec, &w->block);
        w->work = NULL;
        pthread_cond_signal(&w->changed);
    }
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

static int start_worker(Worker *w) {
    if (pthread_mutex_init(&w->lock, NULL)) return 0;
    if (!pthread_cond_init(&w->changed, NULL)) {
        if (!pthread_create(&w->thread, NULL, worker_loop, w)) return 1;
        pthread_cond_destroy(&w->changed);
    }
    pthread_mutex_destroy(&w->lock);
    return 0;
}

void submit(Worker *w, Work work, int parallel) {
    if (parallel && !w->started) w->started = start_worker(w);
    if (!w->started) {
        w->error = work(&w->codec, &w->block);
        return;
    }
    pthread_mutex_lock(&w->lock);
    w->work = work;
    pthread_cond_signal(&w->changed);
    pthread_mutex_unlock(&w->lock);
}

const char *wait_for_block(Worker *w) {
    if (w->started) {
        pthread_mutex_lock(&w->lock);
        while (w->work) pthread_cond_wait(&w->changed, &w->lock);
        pthread_mutex_unlock(&w->lock);
    }
    return w->error;
}

void free_worker(Worker *w) {
    if (w->started) {
        pthread_mutex_lock(&w->lock);
        w->stop = 1;
        pthread_cond_signal(&w->changed);
        pthread_mutex_unlock(&w->lock);
        pthread_join(w->thread, NULL);
        pthread_cond_destroy(&w->changed);
        pthread_mutex_destroy(&w->lock);
    }
    free_codec(&w->codec);
    free(w->block.raw.data);
}
#endif
