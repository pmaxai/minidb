/* Advisory locks between the processes that share a database file
 * (docs/STORAGE.md "Several processes"): POSIX record locks on single
 * bytes far past the end of the file, so they never touch data, need no
 * extra file and vanish with their process.
 *
 * Bytes (from LOCK_BASE): 0 = "the file is open" (shared by everybody who
 * has it open; exclusive while the first one initializes or repairs it),
 * 1 = the write lock (exclusive), 2 = "somebody waits for the write lock"
 * (shared by the waiting ones), 3 = "the write lock is only held to store
 * an index, after the statement was answered" (exclusive; the wait for it
 * is short and does not count), READERS + g = "reading generation g"
 * (shared).
 *
 * POSIX locks belong to the process: closing any descriptor of the file
 * drops them all, and a process never conflicts with itself (threads need
 * their own mutex; pager.c counts pins per generation).
 *
 * Ownership: none; all functions work on the caller's descriptor. */
#ifndef MINIDB_FILELOCK_H
#define MINIDB_FILELOCK_H

#include <stdbool.h>
#include <stdint.h>

enum { FL_OPEN = 0, FL_WRITE = 1, FL_WAITING = 2, FL_ASIDE = 3 };

/* Tries once; false if another process holds a conflicting lock. */
bool fl_try(int fd, int which, bool exclusive);
/* Waits up to timeout_ms (negative: for ever). false = timed out. */
bool fl_wait(int fd, int which, bool exclusive, int timeout_ms);
void fl_release(int fd, int which);
/* Does another process wait for the write lock (in fl_wait)? */
bool fl_write_wanted(int fd);
/* Does another process hold FL_ASIDE? */
bool fl_aside(int fd);

/* "This process reads generation gen": shared, never waits. */
bool fl_reader_add(int fd, uint64_t gen);
void fl_reader_remove(int fd, uint64_t gen);
/* The smallest generation another process reads, or none (UINT64_MAX)
 * below limit. */
uint64_t fl_oldest_reader(int fd, uint64_t limit);

#endif
