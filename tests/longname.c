/* Checks names of more than 31 characters in the C library
 * (runtime/libc/longname.c): open, mkdir, mkfifo, stat, the directory
 * calls, rename, realpath, unlink and rmdir. On Mac OS 9 it does so on the
 * main thread and then on three threads at once, each in a folder of its
 * own; the first use of a long name is on a thread. A 68k Mac's HFS volumes have such names too. On a System without the calls for such names it checks that they
 * fail and that short names work. It prints "all ok" and if long names work at the end. It works
 * in the current folder, on an HFS Plus volume, and leaves nothing there.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CORE "librustc_std_workspace_core-60421b51c905ec7e.rlib"
#define ALLOC "librustc_std_workspace_alloc-f94cb94e44b51df5.rlib"

static int failures;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

#define CHECK(c)                                                          \
  do {                                                                    \
    errno = 0;                                                            \
    if (!(c)) {                                                           \
      printf("FAILED %s, line %d: %s (errno %d)\n", who, __LINE__, #c, errno); \
      pthread_mutex_lock(&lock);                                          \
      failures++;                                                         \
      pthread_mutex_unlock(&lock);                                        \
    }                                                                     \
  } while (0)

/* How many items folder dir has, and how many with this name. */
static int lists(const char *dir, const char *name, int *all) {
  DIR *d = opendir(dir);
  struct dirent *e;
  int n = 0;
  *all = 0;
  while (d && (e = readdir(d)) != NULL) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
      continue;
    n += strcmp(e->d_name, name) == 0;
    ++*all;
  }
  if (d)
    closedir(d);
  return n;
}

static int put(const char *path, int flags, const char *text) {
  int fd = open(path, flags | O_CREAT | O_RDWR, 0644), ok;
  if (fd < 0)
    return 0;
  ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
  return close(fd) == 0 && ok;
}

static int has(const char *path, const char *text) {
  char buf[32] = "";
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return 0;
  if (read(fd, buf, sizeof buf - 1) < 0)
    buf[0] = 0;
  close(fd);
  return strcmp(buf, text) == 0;
}

static void *run(void *arg) {
  const char *who = arg;
  char here[512], dir[700], a[800], b[800], s[800], up[800], real[1024];
  struct stat st;
  int all, fd;
  CHECK(getcwd(here, sizeof here) != NULL);
  snprintf(dir, sizeof dir, "%s/a_folder_with_a_name_longer_than_31_characters_%s", here, who);
  snprintf(a, sizeof a, "%s/" CORE, dir);
  snprintf(b, sizeof b, "%s/" ALLOC, dir);
  snprintf(s, sizeof s, "%s/short", dir);
  /* the letter case of a changed */
  snprintf(up, sizeof up, "%s/LIB%s", dir, &CORE[3]);

  CHECK(stat(dir, &st) < 0 && errno == ENOENT);
  CHECK(mkdir(dir, 0755) == 0);
  CHECK(mkdir(dir, 0755) < 0 && errno == EEXIST);
  CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));

  CHECK(stat(a, &st) < 0 && errno == ENOENT);
  CHECK(open(a, O_RDONLY) < 0 && errno == ENOENT);
  CHECK(unlink(a) < 0 && errno == ENOENT);
  CHECK(put(a, O_EXCL, "first"));
  CHECK(open(a, O_CREAT | O_EXCL | O_RDWR, 0644) < 0 && errno == EEXIST);
  CHECK(stat(a, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 5);
  CHECK(lists(dir, CORE, &all) == 1 && all == 1);
  CHECK(realpath(a, real) && strcmp(real, a) == 0);

  /* a long name to a long one, to a short one and back */
  CHECK(rename(a, b) == 0);
  CHECK(stat(a, &st) < 0 && errno == ENOENT);
  CHECK(lists(dir, ALLOC, &all) == 1 && all == 1);
  CHECK(rename(b, s) == 0 && lists(dir, "short", &all) == 1 && all == 1);
  CHECK(rename(s, a) == 0 && lists(dir, CORE, &all) == 1 && all == 1);
  /* to its own name, and with other letter case */
  CHECK(rename(a, a) == 0 && lists(dir, CORE, &all) == 1 && all == 1);
  CHECK(rename(a, up) == 0 && lists(dir, "LIBrustc_std_workspace_core-60421b51c905ec7e.rlib", &all) == 1 && all == 1);
  CHECK(rename(up, a) == 0 && lists(dir, CORE, &all) == 1 && all == 1);
  /* onto a file, which it replaces */
  CHECK(put(b, 0, "second"));
  CHECK(rename(a, b) == 0 && has(b, "first") && lists(dir, ALLOC, &all) == 1 && all == 1);
  CHECK(put(s, 0, "third"));
  CHECK(rename(s, b) == 0 && has(b, "third") && lists(dir, ALLOC, &all) == 1 && all == 1);
  /* what rename refuses changes nothing */
  CHECK(rename(a, b) < 0 && errno == ENOENT && has(b, "third"));
  CHECK(mkdir(a, 0755) == 0);
  CHECK(rename(b, a) < 0 && errno == EISDIR && has(b, "third"));
  CHECK(rename(a, b) < 0 && errno == ENOTDIR && has(b, "third"));
  /* an open file is not replaced, and every name is as it was */
  CHECK(rmdir(a) == 0 && put(a, 0, "fourth") && put(s, 0, "fifth"));
  fd = open(b, O_RDONLY);
  CHECK(rename(a, b) < 0 && errno == EBUSY);
  CHECK(rename(s, b) < 0 && errno == EBUSY);
  close(fd);
  fd = open(s, O_RDONLY);
  CHECK(rename(a, s) < 0 && errno == EBUSY);
  close(fd);
  CHECK(has(a, "fourth") && has(b, "third") && has(s, "fifth"));
  CHECK(lists(dir, CORE, &all) == 1 && lists(dir, ALLOC, &all) == 1 && lists(dir, "short", &all) == 1 && all == 3);
  CHECK(rename(a, s) == 0 && has(s, "fourth") && unlink(s) == 0);
  CHECK(mkdir(a, 0755) == 0);
  /* into a folder with a long name, and out of it */
  snprintf(up, sizeof up, "%s/" ALLOC, a);
  CHECK(rename(b, up) == 0 && has(up, "third") && lists(a, ALLOC, &all) == 1 && all == 1);
  CHECK(rmdir(a) < 0 && errno == ENOTEMPTY);
  /* not into a folder in itself: the folder keeps its long name */
  snprintf(real, sizeof real, "%s/" CORE, a);
  CHECK(rename(a, real) < 0 && errno == EINVAL && lists(dir, CORE, &all) == 1 && has(up, "third"));
  snprintf(real, sizeof real, "%s/short", a);
  CHECK(rename(a, real) < 0 && errno == EINVAL && lists(dir, CORE, &all) == 1 && has(up, "third"));
  CHECK(rename(up, b) == 0 && has(b, "third") && lists(a, ALLOC, &all) == 0 && all == 0);
  CHECK(rmdir(a) == 0);

  CHECK(unlink(b) == 0);
  CHECK(unlink(b) < 0 && errno == ENOENT);
  CHECK(rmdir(dir) == 0);
  CHECK(stat(dir, &st) < 0 && errno == ENOENT);
  return NULL;
}

/* A System without the calls: long names fail, short ones work. */
static void old_system(void) {
  const char *who = "old";
  CHECK(open("./" CORE, O_CREAT | O_RDWR, 0644) < 0);
  CHECK(mkdir("./" CORE, 0755) < 0);
  CHECK(put("./short", O_EXCL, "first") && has("./short", "first"));
  CHECK(rename("./short", "./" CORE) < 0 && has("./short", "first"));
  CHECK(unlink("./short") == 0);
}

/* The library's first use of a long name, on a thread. */
static void *first(void *fd) {
  *(int *)fd = open("./" CORE, O_CREAT | O_EXCL | O_RDWR, 0644);
  return NULL;
}

int main(void) {
  static char *names[] = {"one", "two", "three"};
  pthread_t t[3];
  const char *who = "main";
  int i, fd = -1, threads = pthread_create(&t[0], NULL, first, &fd) == 0;
  if (threads)
    pthread_join(t[0], NULL);
  else                          /* System 7.1 without the Thread Manager */
    first(&fd);
  if (fd < 0) {
    old_system();
  } else {
    close(fd);
    CHECK(unlink("./" CORE) == 0);
    /* names alone, in the current folder */
    CHECK(put(CORE, O_EXCL, "alone") && has("./" CORE, "alone"));
    CHECK(rename(CORE, ALLOC) == 0 && has(ALLOC, "alone") && !has(CORE, "alone"));
    CHECK(rename(ALLOC, "short") == 0 && rename("short", CORE) == 0 && has(CORE, "alone"));
    CHECK(unlink(CORE) == 0 && open(CORE, O_RDONLY) < 0 && errno == ENOENT);
    run("main");
    for (i = 0; threads && i < 3; i++)
      CHECK(pthread_create(&t[i], NULL, run, names[i]) == 0);
    for (i = 0; threads && i < 3; i++)
      pthread_join(t[i], NULL);
  }
  i = failures;
  if (i)
    printf("%d failures\n", i);
  else
    printf("all ok, long names: %s\n", fd < 0 ? "no" : "yes");
  return i != 0;
}
