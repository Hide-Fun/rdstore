// Host-specific POSIX constants and ancillary data for the Rust executable.
// Nothing in this translation unit uses R or is linked into the R library.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#if !defined(MSG_NOSIGNAL) && !defined(SO_NOSIGPIPE)
#error The Rust backend needs per-socket or per-message SIGPIPE suppression.
#endif

void rd_file_mask(unsigned int mask) {
    umask((mode_t)mask);
}

// Do not retain unrelated R connections for the life of a session.
// On macOS posix_spawn already closed everything except descriptors 0..3.
static void close_inherited(void) {
#ifndef POSIX_SPAWN_CLOEXEC_DEFAULT
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 4U, ~0U, 0) == 0) return;
#endif
    long limit = sysconf(_SC_OPEN_MAX);
    for (long fd = 4; fd < limit; fd++) close((int)fd);
#endif
}

int rd_reader_openat(int dir, const char *path) {
    return openat(dir, path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}

int rd_block_status(int dir, const char *name) {
    struct stat info;
    if (fstatat(dir, name, &info, 0) == 0) return S_ISREG(info.st_mode) ? 1 : -1;
    return errno == ENOENT ? 0 : -2;
}

void *rd_map_packet(size_t size) {
    struct stat info;
    close_inherited();
    // macOS rounds a POSIX shared memory object's size up to a page.
    // The protocol separately checks the exact logical packet size.
    if (fstat(3, &info) != 0 || info.st_size < (off_t)size) return NULL;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, 3, 0);
    close(3);
    return p == MAP_FAILED ? NULL : p;
}

// The first request in each stream carries an owned directory descriptor.
int rd_receive(int *dir) {
    unsigned char code;
    struct iovec iov = {&code, 1};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    ssize_t n;
    do { n = recvmsg(0, &msg, 0); } while (n < 0 && errno == EINTR);
    if (n != 1 || (msg.msg_flags & MSG_CTRUNC)) return 0;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (c) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
            c->cmsg_len != CMSG_LEN(sizeof(int))) return 0;
        memcpy(dir, CMSG_DATA(c), sizeof(int));
        struct stat info;
        if (fstat(*dir, &info) != 0 || !S_ISDIR(info.st_mode)) return 0;
    }
    return code;
}

int rd_reply(void) {
    ssize_t n;
    do { n = send(0, ".", 1, 0); } while (n < 0 && errno == EINTR);
    return n == 1;
}
