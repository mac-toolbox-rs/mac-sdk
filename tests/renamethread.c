/* Checks rename onto a path that other threads use at the same time
 * (runtime/libc/files.c and mp.c). One thread renames a new file onto
 * "rt/target" again and again, and the others open the path with O_CREAT,
 * make a folder and a FIFO there, look it up, unlock it, set its date, and
 * delete a second target. The path is never empty for them: rename puts the
 * old file aside before the new one is in its place, and the other calls
 * wait for that. So nothing but EBUSY (the target is open) may stop a
 * rename, and no file with a "~rename" name may stay. With preemptive
 * threads (PowerPC, Mac OS 9) the calls meet in the middle of a rename; in
 * the simulators the threads are cooperative, and the test checks only the
 * results. It prints one "ok" line per check, then "all ok".
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <utime.h>
#include <sys/stat.h>

/* tests/run.sh runs few of them; a run on Mac OS 9 needs about 1000 to
   meet each moment of a rename. */
#ifndef RENAMES
#define RENAMES 40
#endif

static volatile int done;
static int failures;

/* What one thread did, and the first result that was wrong. */
struct count {
  int calls;
  int bad;                    /* the number of the first call that failed */
  int err;                    /* errno then */
  int busy;                   /* renames stopped by EBUSY */
};
static struct count renamed, opened, made, set, deleted;

#define CHECK(c, n, ok)                                                                            \
  do {                                                                                             \
    (c)->calls++;                                                                                  \
    if (!(ok) && !(c)->bad) {                                                                      \
      (c)->err = errno;                                                                            \
      (c)->bad = (n);                                                                              \
    }                                                                                              \
  } while (0)

static int make(const char *path) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  int ok = fd >= 0 && write(fd, "new", 3) == 3;
  if (fd >= 0)
    close(fd);
  return ok;
}

static void replace(const char *from, const char *to) {
  CHECK(&renamed, 1, make(from));
  if (rename(from, to) == 0)
    renamed.calls++;
  else if (errno == EBUSY)
    renamed.busy++;
  else
    CHECK(&renamed, 2, 0);
}

static void *renames(void *arg) {
  int i;
  (void)arg;
  for (i = 0; i < RENAMES; i++) {
    replace("rt/new", "rt/target");
    replace("rt/new2", "rt/target2");
    sched_yield();
  }
  done = 1;
  return NULL;
}

/* The path always has a file with the text "new". A file made between two
   steps of a rename would be empty. */
static void *opens(void *arg) {
  char buf[8];
  int fd;
  (void)arg;
  while (!done) {
    fd = open("rt/target", O_RDWR | O_CREAT, 0644);
    CHECK(&opened, 1, fd >= 3);
    if (fd >= 0) {
      CHECK(&opened, 2, read(fd, buf, sizeof buf) == 3 && memcmp(buf, "new", 3) == 0);
      close(fd);
    }
    fd = open("rt/target", O_RDWR | O_CREAT | O_EXCL, 0644);
    CHECK(&opened, 3, fd == -1 && errno == EEXIST);
    if (fd >= 0)
      close(fd);
    sched_yield();
  }
  return NULL;
}

static void *makes(void *arg) {
  (void)arg;
  while (!done) {
    CHECK(&made, 1, mkdir("rt/target", 0755) == -1 && errno == EEXIST);
    CHECK(&made, 2, mkfifo("rt/target", 0644) == -1 && errno == EEXIST);
    sched_yield();
  }
  return NULL;
}

static void *sets(void *arg) {
  struct utimbuf t = {1000000000, 1000000000};
  struct stat st;
  (void)arg;
  while (!done) {
    CHECK(&set, 1, stat("rt/target", &st) == 0);
    CHECK(&set, 2, chmod("rt/target", 0644) == 0);
    CHECK(&set, 3, utime("rt/target", &t) == 0);
    sched_yield();
  }
  return NULL;
}

/* Only this thread deletes the second target, and it makes it again. */
static void *deletes(void *arg) {
  (void)arg;
  while (!done) {
    CHECK(&deleted, 1, unlink("rt/target2") == 0);
    CHECK(&deleted, 2, make("rt/target2"));
    sched_yield();
  }
  return NULL;
}

static void report(const char *what, const struct count *c) {
  int ok = !c->bad && c->calls > 0;
  printf("%s %s: check %d, errno %d\n", ok ? "ok" : "FAILED", what, c->bad, c->err);
  failures += !ok;
}

int main(void) {
  static void *(*const threads[])(void *) = {renames, opens, makes, sets, deletes};
  enum { COUNT = sizeof threads / sizeof *threads };
  pthread_t t[COUNT];
  struct dirent *e;
  DIR *d;
  int i, stray = 0, items = 0;
  mkdir("rt", 0755);
  failures += !make("rt/target") + !make("rt/target2");
  for (i = 0; i < COUNT; i++)
    failures += pthread_create(&t[i], NULL, threads[i], NULL) != 0;
  for (i = 0; i < COUNT; i++)
    pthread_join(t[i], NULL);
  report("rename", &renamed);
  report("open with O_CREAT", &opened);
  report("mkdir and mkfifo", &made);
  report("stat, chmod and utime", &set);
  report("unlink", &deleted);
  d = opendir("rt");
  while (d && (e = readdir(d)) != NULL) {
    stray += strncmp(e->d_name, "~rename", 7) == 0;
    items++;
  }
  if (d)
    closedir(d);
  printf("%s no file is left aside: %d of %d\n", stray ? "FAILED" : "ok", stray, items);
  failures += stray;
  printf("calls: rename %d (EBUSY %d), open %d, make %d, set %d, delete %d\n", renamed.calls,
         renamed.busy, opened.calls, made.calls, set.calls, deleted.calls);
  unlink("rt/new");
  unlink("rt/new2");
  unlink("rt/target");
  unlink("rt/target2");
  failures += !stray && rmdir("rt") != 0;
  printf(failures ? "FAILED\n" : "all ok\n");
  return 0;
}
