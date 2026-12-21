/* Checks the C library (runtime/libc) on a System that does not have all
 * the calls that it uses: each function works, or it fails with errno
 * set. A call to a trap that the System does not have is a system error
 * on a Mac, and it stops tools/sim68k.py. tests/run.sh runs it there with
 * --system6 (no Gestalt), with --rom64k (no HFS calls either) and without
 * them, and checks the console output: one "ok" line per check, then "all
 * ok".
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <Gestalt.h>
#include <OSUtils.h>

int shm_open(const char *name, int flags, mode_t mode);
int shm_unlink(const char *name);

/* time.h gives CLOCK_MONOTONIC only with _GNU_SOURCE. */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 4
#endif

static int failures;

/* Prints one check's result, and counts the failures. */
static void check(const char *what, int ok) {
  printf("%s %s\n", ok ? "ok" : "FAILED", what);
  if (!ok)
    failures++;
}

/* A thread that gives its argument. */
static void *thread(void *arg) {
  return arg;
}

/* What the library asks Gestalt for. */
static void check_gestalt(void) {
  int gestalt = TrapAvailable(_Gestalt);
  struct utsname u;
  struct timespec a, b;
  pthread_t t;
  void *res;
  char *p;
  int r, fd;
  printf("Gestalt: %s\n", gestalt ? "yes" : "no");
  check("uname", uname(&u) == 0 && strcmp(u.sysname, "MacOS") == 0 &&
                     (gestalt || strcmp(u.release, "0.0.0") == 0));
  /* More than the heap has: from temporary memory, or not at all. */
  p = malloc((size_t)4 << 20);
  if (p)
    *(volatile char *)p = 1;
  check("malloc of a large block", p ? gestalt : errno == ENOMEM);
  free(p);
  r = pthread_create(&t, NULL, thread, &failures);
  check("pthread_create", gestalt ? r == 0 && pthread_join(t, &res) == 0 && res == &failures
                                  : r == EAGAIN);
  check("sched_yield", sched_yield() == 0);
  check("usleep", clock_gettime(CLOCK_MONOTONIC, &a) == 0 && usleep(50000) == 0 &&
                      clock_gettime(CLOCK_MONOTONIC, &b) == 0 &&
                      (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 >= 40);
  fd = socket(AF_UNIX, SOCK_STREAM, 0);
  check("socket AF_UNIX", fd >= 0 ? gestalt && close(fd) == 0 : errno == EAFNOSUPPORT);
}

/* Tells if a call did what it must: it works where the System has the HFS
   calls, and it fails with ENOSYS on the 64K ROM. */
static int hfs_call(int hfs, int worked) {
  return hfs ? worked : !worked && errno == ENOSYS;
}

/* The file functions, with and without the HFS calls. */
static void check_files(void) {
  int hfs = TrapAvailable(0xA260 /* _HFSDispatch */);
  struct timespec times[2] = {{1000000000, 0}, {1000000000, 0}};
  struct stat st;
  char buf[64];
  DIR *d;
  int fd, r;
  printf("HFS calls: %s\n", hfs ? "yes" : "no");
  fd = open("old.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
  check("open", fd >= 3 && write(fd, "0123456789", 10) == 10);
  check("lseek and read", lseek(fd, 4, SEEK_SET) == 4 && read(fd, buf, 2) == 2 &&
                              memcmp(buf, "45", 2) == 0);
  check("fstat", hfs_call(hfs, fstat(fd, &st) == 0 && st.st_size == 10));
  check("futimens", hfs_call(hfs, futimens(fd, times) == 0));
  check("fchmod", hfs_call(hfs, fchmod(fd, 0644) == 0));
  check("fsync", fsync(fd) == 0);
  check("close", close(fd) == 0);
  check("stat of a file", stat("old.txt", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 10);
  check("chmod", chmod("old.txt", 0444) == 0 && access("old.txt", W_OK) != 0 &&
                     chmod("old.txt", 0644) == 0 && access("old.txt", W_OK) == 0);
  check("stat of a missing file", stat("none.txt", &st) != 0 && errno == ENOENT);
  check("rename", rename("old.txt", "new.txt") == 0 && access("new.txt", F_OK) == 0);
  {
    /* Onto a file; from a missing file; to itself. */
    FILE *f = fopen("old.txt", "w");
    fputs("other", f);
    fclose(f);
    check("rename onto a file", rename("new.txt", "old.txt") == 0 && access("new.txt", F_OK) != 0 &&
                                    stat("old.txt", &st) == 0 && st.st_size == 10);
    check("rename of a missing file", rename("none.txt", "old.txt") != 0 && errno == ENOENT &&
                                          access("old.txt", F_OK) == 0);
    check("rename to itself", rename("old.txt", "old.txt") == 0 && access("old.txt", F_OK) == 0);
    check("rename, letter case", rename("old.txt", "Old.txt") == 0 && access("Old.txt", F_OK) == 0);
    check("rename back", rename("old.txt", "new.txt") == 0 && access("new.txt", F_OK) == 0);
  }
  check("stat of the folder", hfs_call(hfs, stat(".", &st) == 0));
  check("getcwd", hfs_call(hfs, getcwd(buf, sizeof buf) != NULL));
  d = opendir(".");
  check("opendir", hfs_call(hfs, d != NULL));
  if (d)
    closedir(d);
  r = mkdir("olddir", 0755);
  check("mkdir", r == 0 ? hfs : errno == ENOTSUP);   /* also on an MFS volume */
  if (r == 0) {
    check("rename into a folder", rename("new.txt", "olddir/a.txt") == 0 &&
                                      rename("olddir/a.txt", "new.txt") == 0);
    check("rmdir", rmdir("olddir") == 0);
  } else {
    check("rename into a folder", rename("new.txt", "olddir/a.txt") != 0);
  }
  check("remove", remove("new.txt") == 0);
  fd = shm_open("/old", O_RDWR | O_CREAT, 0600);
  check("shm_open", hfs_call(hfs, fd >= 3 && ftruncate(fd, 16) == 0 && close(fd) == 0 &&
                                      shm_unlink("/old") == 0));
}

int main(void) {
  check_gestalt();
  check_files();
  printf(failures ? "FAILED\n" : "all ok\n");
  return 0;
}
