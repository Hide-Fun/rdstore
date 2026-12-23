// A private, lazily spawned Rust process. Only the R thread calls this code.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "stream.h"

#ifdef RDSTORE_RUST
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#define RD_ENVIRON (*_NSGetEnviron())
#else
extern char **environ;
#define RD_ENVIRON environ
#endif

struct Session {
    pid_t owner, child;
    int socket;
    Packet *packet;
};

static Session *idle;
static const size_t mapping_size = 2 * sizeof(Packet);
static char program[PATH_MAX], temporary[PATH_MAX];

// Prefer an anonymous memory object. A private, immediately unlinked file
// in R's temporary directory also works in restricted environments.
static int shared_buffer(void) {
    int fd = -1;
#if defined(__APPLE__)
    char name[32];
    snprintf(name, sizeof(name), "/rdstore-%ld", (long)getpid());
    fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd >= 0 && shm_unlink(name)) {
        close(fd);
        return -1;
    }
#elif defined(__linux__) && defined(SYS_memfd_create)
    fd = syscall(SYS_memfd_create, "rdstore", 0);
#endif
    if (fd < 0) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/rdstore-XXXXXX", temporary) >= (int)sizeof(path))
            return -1;
        fd = mkstemp(path);
        if (fd < 0) return -1;
        if (unlink(path)) {
            close(fd);
            return -1;
        }
    }
    if (ftruncate(fd, mapping_size)) {
        close(fd);
        return -1;
    }
    return fd;
}

// Map the channel to stdin and the buffer to descriptor 3. Do not borrow
// the R console or let keyboard interrupts reach the child or its threads.
static int launch(Session *s, int socket, int buffer) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions)) return 0;
    if (posix_spawnattr_init(&attr)) {
        posix_spawn_file_actions_destroy(&actions);
        return 0;
    }
    int ok = 0;
    int peer = fcntl(socket, F_DUPFD_CLOEXEC, 4);
    int shared = fcntl(buffer, F_DUPFD_CLOEXEC, 4);
    sigset_t mask, defaults;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGTERM);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    if (peer < 0 || shared < 0 ||
        posix_spawnattr_setsigmask(&attr, &mask) ||
        posix_spawnattr_setsigdefault(&attr, &defaults) ||
        posix_spawnattr_setflags(&attr, flags) ||
        posix_spawn_file_actions_adddup2(&actions, peer, 0) ||
        posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0) ||
        posix_spawn_file_actions_adddup2(&actions, 1, 2) ||
        posix_spawn_file_actions_adddup2(&actions, shared, 3)) goto done;
    char *argv[] = {program, "--serve", NULL};
    pid_t pid;
    if (!posix_spawn(&pid, program, &actions, &attr, argv, RD_ENVIRON)) {
        s->child = pid;
        ok = 1;
    }
done:
    if (peer >= 0) close(peer);
    if (shared >= 0) close(shared);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return ok;
}

static Session *start(void) {
    Session *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    int pair[2] = {-1, -1};
    int buffer = shared_buffer();
    if (buffer < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, pair) ||
        fcntl(pair[0], F_SETFD, FD_CLOEXEC)) goto fail;
    // Wait directly for replies, waking periodically to check R interrupts.
    // This is a receive interval, never a deadline on an operation.
    struct timeval interval = {.tv_usec = 100000};
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &interval, sizeof(interval))) goto fail;
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) goto fail;
#endif
    s->packet = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED, buffer, 0);
    if (s->packet == MAP_FAILED || !launch(s, pair[1], buffer)) goto fail;
    close(buffer);
    close(pair[1]);
    s->socket = pair[0];
    s->owner = getpid();
    return s;
fail:
    if (s->packet && s->packet != MAP_FAILED) munmap(s->packet, mapping_size);
    if (buffer >= 0) close(buffer);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    free(s);
    return NULL;
}

static void release(Session *s) {
    if (!s) return;
    // A forked R process must only close its own descriptors.
    if (s->owner == getpid()) {
        shutdown(s->socket, SHUT_WR);
        // Allow about 250 ms for outstanding writes and thread cleanup.
        // A reply can already be queued when R interrupts a stream, so
        // check for process exit directly even if the socket is readable.
        for (int delay = 1; ; delay *= 2) {
            pid_t status;
            do { status = waitpid(s->child, NULL, WNOHANG); } while (status < 0 && errno == EINTR);
            if (status != 0) break;
            if (delay > 128) {
                kill(s->child, SIGKILL);
                while (waitpid(s->child, NULL, 0) < 0 && errno == EINTR) {}
                break;
            }
            poll(NULL, 0, delay);
        }
    }
    close(s->socket);
    munmap(s->packet, mapping_size);
    free(s);
}

SEXP rust_setup(SEXP path, SEXP tmp) {
    release(idle);
    idle = NULL;
    program[0] = 0;
    if (path == R_NilValue) return R_NilValue;
    if (TYPEOF(path) != STRSXP || XLENGTH(path) != 1 || STRING_ELT(path, 0) == NA_STRING ||
        TYPEOF(tmp) != STRSXP || XLENGTH(tmp) != 1 || STRING_ELT(tmp, 0) == NA_STRING)
        Rf_error("Invalid Rust worker paths");
    const char *dir = Rf_translateChar(STRING_ELT(tmp, 0));
    if (strlen(dir) >= sizeof(temporary)) return Rf_ScalarLogical(FALSE);
    strcpy(temporary, dir);
    const char *exe = Rf_translateChar(STRING_ELT(path, 0));
    struct stat info;
    if (exe[0] != '/' || strlen(exe) >= sizeof(program) || stat(exe, &info) ||
        !S_ISREG(info.st_mode) || access(exe, X_OK))
        return Rf_ScalarLogical(FALSE);
    strcpy(program, exe);
    return Rf_ScalarLogical(TRUE);
}

// An idle channel must have no reply pending. Detect both EOF and unexpected
// data without setting up a poll set for every backend selection and stream.
static int idle_channel(int socket) {
#ifdef MSG_DONTWAIT
    char byte;
    ssize_t n;
    do { n = recv(socket, &byte, 1, MSG_PEEK | MSG_DONTWAIT); } while (n < 0 && errno == EINTR);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
#else
    struct pollfd check = {.fd = socket, .events = POLLIN};
    return poll(&check, 1, 0) == 0;
#endif
}

// Automatic selection can still use C if spawning is disallowed. Once
// requests have started, transport and codec errors always propagate to R.
int rd_rust_ready(void) {
    if (!program[0]) return 0;
    if (idle && (idle->owner != getpid() || !idle_channel(idle->socket))) {
        release(idle);
        idle = NULL;
    }
    if (!idle) idle = start();
    return idle != NULL;
}

void rd_job_start(RustJob *job, int dir, int threads, size_t length) {
    // A nested call during R serialization or restoration gets a separate
    // process and mapping while the outer stream owns its session.
    if (!rd_rust_ready()) Rf_error("Cannot start Rust worker process");
    Session *s = idle;
    idle = NULL;
    job->session = s;
    job->dir = dir;
    job->packet = s->packet;
    // The first packet describes the stream. A long-lived child must
    // respect changes to R's file creation mask between saves.
    s->packet->workers = threads;
    s->packet->length = length;
    if (!length) {
        mode_t mask = umask(0777);
        umask(mask);
        s->packet->file_mask = mask;
    }
    s->packet[0].count = s->packet[1].count = 0;
}

// Pass the directory once, so relative paths and renames have exactly the
// semantics of the descriptor opened by the R process. No shell or port.
void rd_job_send(RustJob *job, unsigned char command) {
    Session *s = job->session;
    if (job->pending) Rf_error("Unfinished Rust worker request");
    // The high bit selects the packet. Ownership returns with the reply.
    if (job->packet != s->packet) command |= 0x80;
    job->packet->version = RD_PROTOCOL;
    job->packet->packet_size = sizeof(Packet);
    struct iovec iov = {&command, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    if (!job->active) {
        msg.msg_control = control.bytes;
        msg.msg_controllen = sizeof(control.bytes);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &job->dir, sizeof(int));
    }
    // An interrupt or broken connection discards this session. Never
    // reissue a partially completed operation on a different backend.
    job->active = 1;
    job->pending = job->packet;
    job->packet = job->pending == s->packet ? s->packet + 1 : s->packet;
    ssize_t n;
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0; // SO_NOSIGPIPE is set at socket creation.
#endif
    do { n = sendmsg(s->socket, &msg, flags); } while (n < 0 && errno == EINTR);
    if (n != 1) Rf_error("Rust worker process stopped unexpectedly");
}

Packet *rd_job_wait(RustJob *job) {
    Session *s = job->session;
    Packet *p = job->pending;
    if (!p) Rf_error("Missing Rust worker request");
    char reply;
    ssize_t n;
    for (;;) {
        n = recv(s->socket, &reply, 1, 0);
        if (n >= 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) break;
        R_CheckUserInterrupt();
    }
    if (n != 1 || reply != '.') Rf_error("Rust worker process stopped unexpectedly");
    if (p->version != RD_PROTOCOL || p->packet_size != sizeof(Packet) ||
        p->finished > 1 || p->error[sizeof(p->error) - 1])
        Rf_error("Invalid Rust worker response");
    job->active = !p->finished;
    job->pending = NULL;
    return p;
}

void rd_job_end(RustJob *job) {
    if (!job->session) return;
    if (job->active || idle || !program[0]) release(job->session);
    else idle = job->session;
    job->session = NULL;
}

#else
SEXP rust_setup(SEXP path, SEXP tmp) {
    return Rf_ScalarLogical(FALSE);
}
#endif
