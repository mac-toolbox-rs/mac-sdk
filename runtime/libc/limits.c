/* getpagesize, getrlimit and setrlimit.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <errno.h>
#include <sys/resource.h>
#include <unistd.h>

/* The page of Mac OS's virtual memory. */
int getpagesize(void) {
  return 4096;
}

/* The library has a limit on open files alone (sysconf). What the others
   limit, Mac OS sets when it starts a program, or not at all. */
int getrlimit(int resource, struct rlimit *r) {
  if (resource < RLIMIT_CPU || resource > RLIMIT_AS) {
    errno = EINVAL;
    return -1;
  }
  r->rlim_cur = r->rlim_max = resource == RLIMIT_NOFILE ? (rlim_t)sysconf(_SC_OPEN_MAX) : RLIM_INFINITY;
  return 0;
}

/* No limit can be changed. Setting what it is already succeeds. */
int setrlimit(int resource, const struct rlimit *want) {
  struct rlimit r;
  if (getrlimit(resource, &r) != 0)
    return -1;
  if (want->rlim_cur == r.rlim_cur && want->rlim_max == r.rlim_max)
    return 0;
  errno = EPERM;
  return -1;
}
