/* Folder descriptors and the calls that take one (runtime/libc/at.c), made by
 * threads. tests/libc.c checks what the calls do on the main thread. With
 * preemptive threads (PowerPC, Mac OS 9) a thread is an MP task, which makes
 * these calls itself or has the main thread make them (route.c); in the
 * simulators the threads are cooperative. Each thread works in a folder of
 * its own, and all of them use one more folder descriptor, which the main
 * thread closes while they run. It prints one "ok" line per check, then
 * "all ok".
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>

#define THREADS 4
#define ROUNDS 5

static int shared;            /* the folder descriptor that main closes */
static volatile int done;

struct result {
  int bad;                    /* the number of the first check that failed */
  int err;                    /* errno then */
  volatile int opened;        /* files opened with the shared descriptor */
  volatile int ended;
};

#define CHECK(n, ok)                                                                               \
  do {                                                                                             \
    if (!(ok) && !r->bad) {                                                                        \
      r->bad = (n);                                                                                \
      r->err = errno;                                                                              \
    }                                                                                              \
  } while (0)

/* The calls in folder name, ROUNDS times. */
static void work(const char *name, struct result *r) {
  char path[64], buf[8];
  struct stat st;
  struct statvfs vs;
  struct timeval tv[2] = {{1000000000, 0}, {1000000000, 0}};
  struct dirent *e;
  DIR *d;
  int dir, fd, i, n;
  mkdir(name, 0755);
  for (i = 0; i < ROUNDS && !r->bad; i++) {
    dir = open(name, O_RDONLY | O_DIRECTORY);
    CHECK(1, dir >= 3);
    CHECK(2, fstat(dir, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(3, read(dir, buf, 1) == -1 && errno == EISDIR);
    fd = openat(dir, "f", O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(4, fd >= 3 && write(fd, "0123456789", 10) == 10 && close(fd) == 0);
    snprintf(path, sizeof path, "%s/f", name);
    CHECK(5, truncate(path, 4) == 0 && stat(path, &st) == 0 && st.st_size == 4);
    CHECK(6, utimes(path, tv) == 0 && stat(path, &st) == 0 && st.st_mtim.tv_sec == 1000000000);
    CHECK(7, fchmodat(dir, "f", 0444, 0) == 0 && access(path, W_OK) != 0);
    CHECK(8, fchmodat(dir, "f", 0644, 0) == 0 && access(path, W_OK) == 0);
    CHECK(9, statvfs(path, &vs) == 0 && vs.f_blocks > 0 && vs.f_bsize > 0);
    CHECK(10, openat(dir, "none", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(11, link(path, "x") == -1 && errno == ENOTSUP);
    CHECK(21, truncate("at/fifo", 0) == -1 && errno == EINVAL);
    n = 0;
    fd = dup(dir);
    d = fdopendir(fd);
    CHECK(12, d != NULL);
    while (d && (e = readdir(d)) != NULL)
      n += strcmp(e->d_name, "f") == 0 ? 1 : 100;
    CHECK(13, n == 1);
    CHECK(14, d && closedir(d) == 0);
    CHECK(15, unlinkat(dir, "f", 0) == 0 && access(path, F_OK) != 0);
    CHECK(16, close(dir) == 0);
  }
  CHECK(17, unlinkat(AT_FDCWD, name, AT_REMOVEDIR) == 0);
  /* The shared descriptor: it works until main has closed it. Then it
     gives EBADF, or ENOTDIR or ENOENT when another thread's file or folder
     got its number. */
  while (!r->bad) {
    fd = openat(shared, "in", O_RDONLY);
    if (fd < 0) {
      CHECK(18, done);
      CHECK(20, errno == EBADF || errno == ENOTDIR || errno == ENOENT);
      break;
    }
    CHECK(19, read(fd, buf, 2) == 2 && memcmp(buf, "in", 2) == 0);
    close(fd);
    r->opened++;
    sched_yield();
  }
  r->ended = 1;
}

static struct result results[THREADS];

static void *thread(void *arg) {
  static const char *const names[THREADS] = {"at0", "at1", "at2", "at3"};
  int i = (int)((struct result *)arg - results);
  work(names[i], &results[i]);
  return NULL;
}

int main(void) {
  pthread_t t[THREADS];
  int i, fd, failures = 0;
  mkdir("at", 0755);
  fd = open("at/in", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  failures += write(fd, "in", 2) != 2;
  close(fd);
  failures += mkfifo("at/fifo", 0644) != 0;
  shared = open("at", O_RDONLY);
  failures += shared < 3;
  for (i = 0; i < THREADS; i++)
    failures += pthread_create(&t[i], NULL, thread, &results[i]) != 0;
  /* Until each thread has used the shared descriptor. */
  for (i = 0; i < THREADS; i++)
    while (results[i].opened < 3 && !results[i].ended)
      usleep(1000);
  done = 1;
  close(shared);
  for (i = 0; i < THREADS; i++) {
    pthread_join(t[i], NULL);
    printf("%s thread %d: check %d, errno %d\n", results[i].bad ? "FAILED" : "ok", i,
           results[i].bad, results[i].err);
    failures += results[i].bad != 0;
  }
  remove("at/in");
  remove("at/fifo");
  failures += rmdir("at") != 0;
  printf(failures ? "FAILED\n" : "all ok\n");
  return 0;
}
