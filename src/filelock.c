/* Record locks between processes: see filelock.h. */
#include "filelock.h"

#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

/* Past any file the 32-bit page numbers can address. */
#define LOCK_BASE ((off_t)1 << 61)
#define READERS ((off_t)1 << 20)
/* Generations wrap in the lock range (never two live ones that far apart). */
#define READER_SPAN ((uint64_t)1 << 56)

static bool set_lock(int fd, off_t at, short type) {
    struct flock fl = {0};
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = at;
    fl.l_len = 1;
    int r;
    do r = fcntl(fd, F_SETLK, &fl);
    while (r < 0 && errno == EINTR);
    return r == 0;
}

bool fl_try(int fd, int which, bool exclusive) {
    return set_lock(fd, LOCK_BASE + which, exclusive ? F_WRLCK : F_RDLCK);
}

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Polls (there is no timed wait for record locks): fast at first, as
 * most write transactions take well under a millisecond, then at most
 * every millisecond. */
bool fl_wait(int fd, int which, bool exclusive, int timeout_ms) {
    if (fl_try(fd, which, exclusive)) return true;
    int64_t end = timeout_ms < 0 ? INT64_MAX : now_us() + (int64_t)timeout_ms * 1000;
    long us = 20;
    bool got = false, told = false;
    while (!got) {
        int64_t left = end - now_us();
        if (left <= 0) {
            got = fl_try(fd, which, exclusive);
            break;
        }
        if (which == FL_WRITE && !told && us > 100) told = set_lock(fd, LOCK_BASE + FL_WAITING, F_RDLCK);
        if ((int64_t)us > left) us = (long)left;
        struct timespec ts = {0, us * 1000};
        nanosleep(&ts, NULL);
        got = fl_try(fd, which, exclusive);
        us = us * 3 / 2 < 1000 ? us * 3 / 2 : 1000;
    }
    if (told) set_lock(fd, LOCK_BASE + FL_WAITING, F_UNLCK);
    return got;
}

/* Does another process hold the byte, shared or not? */
static bool held(int fd, int which) {
    struct flock fl = {0};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = LOCK_BASE + which;
    fl.l_len = 1;
    return fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type != F_UNLCK;
}

bool fl_write_wanted(int fd) { return held(fd, FL_WAITING); }

bool fl_aside(int fd) { return held(fd, FL_ASIDE); }

void fl_release(int fd, int which) { set_lock(fd, LOCK_BASE + which, F_UNLCK); }

static off_t reader_byte(uint64_t gen) { return LOCK_BASE + READERS + (off_t)(gen % READER_SPAN); }

bool fl_reader_add(int fd, uint64_t gen) { return set_lock(fd, reader_byte(gen), F_RDLCK); }

void fl_reader_remove(int fd, uint64_t gen) { set_lock(fd, reader_byte(gen), F_UNLCK); }

uint64_t fl_oldest_reader(int fd, uint64_t limit) {
    uint64_t oldest = UINT64_MAX, hi = limit % READER_SPAN;
    /* the kernel names some conflicting lock, not the lowest: look again
     * below each one found */
    while (hi > 0) {
        struct flock fl = {0};
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = LOCK_BASE + READERS;
        fl.l_len = (off_t)hi;
        int r;
        do r = fcntl(fd, F_GETLK, &fl);
        while (r < 0 && errno == EINTR);
        if (r < 0) return 0; /* unknown: treat every page as in use */
        if (fl.l_type == F_UNLCK) break;
        uint64_t at = fl.l_start < LOCK_BASE + READERS ? 0 : (uint64_t)(fl.l_start - LOCK_BASE - READERS);
        if (at >= hi) break;
        oldest = at;
        hi = at;
    }
    return oldest;
}
