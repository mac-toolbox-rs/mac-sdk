/* The process and resource functions that have no meaning on a Mac, for
 * programs that link to them (LLVM's Support library is one).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

/* time.h gives CLOCK_MONOTONIC only with _GNU_SOURCE. */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 4
#endif

/* Mac OS puts no limits on a program that these calls could change. */
int getrlimit(int what, struct rlimit *r) {
  if (what < RLIMIT_CPU || what > RLIMIT_AS) {
    errno = EINVAL;
    return -1;
  }
  r->rlim_cur = r->rlim_max = RLIM_INFINITY;
  return 0;
}

/* Succeeds and keeps nothing. */
int setrlimit(int what, const struct rlimit *r) {
  if (what < RLIMIT_CPU || what > RLIMIT_AS || r->rlim_cur > r->rlim_max) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}

/* Mac OS does not count the processor time of a program: the user time is
   that of CLOCK_MONOTONIC, so a difference is the time that passed. */
int getrusage(int who, struct rusage *u) {
  struct timespec t = {0, 0};
  if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN) {
    errno = EINVAL;
    return -1;
  }
  memset(u, 0, sizeof *u);
  if (who == RUSAGE_SELF && clock_gettime(CLOCK_MONOTONIC, &t) == 0) {
    u->ru_utime.tv_sec = t.tv_sec;
    u->ru_utime.tv_usec = t.tv_nsec / 1000;
  }
  return 0;
}

int getpagesize(void) {
  return 4096;
}

/* No signal comes from outside the program (posix.c, pause). */
unsigned alarm(unsigned secs) {
  (void)secs;
  return 0;
}

int sigaltstack(const stack_t *restrict ss, stack_t *restrict old) {
  (void)ss;
  (void)old;
  errno = ENOSYS;
  return -1;
}

/* The program is already the leader of its session (getsid). */
pid_t setsid(void) {
  errno = EPERM;
  return -1;
}
