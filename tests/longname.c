/* Checks names of more than 31 characters, and names with characters that
 * MacRoman lacks, in the C library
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

/* Names in UTF-8 of which MacRoman lacks a character, or of more than 31
   characters with accents. Without the calls they cannot be made. */
#define NIHON "\xE6\x97\xA5\xE6\x9C\xAC"
#define E_ACUTE "\xC3\xA9"
static int unicode(void) {
  static const char *const names[] = {
      NIHON ".txt", "\xF0\x9F\x98\x80", "caf" E_ACUTE " " NIHON,
      "r" E_ACUTE "sum" E_ACUTE " with a name of more than 31 characters",
      "Za\xC5\xBC\xC3\xB3\xC5\x82\xC4\x87" /* z and c with marks that MacRoman lacks */};
  enum { NAMES = sizeof names / sizeof *names };
  const char *who = "unicode";
  char here[512], path[700], want[700], real[1024], many[2 + 90 * 3 + 1] = "u/";
  struct dirent *e;
  struct stat st;
  DIR *d;
  int i, all;
  CHECK(mkdir("u", 0755) == 0);
  if (!put("u/" NIHON, O_EXCL, "x")) {
    CHECK(open("u/" NIHON, O_CREAT | O_RDWR, 0644) < 0 && errno == EILSEQ);
    CHECK(open("u/" NIHON, O_RDONLY) < 0 && errno == ENOENT);
    CHECK(rmdir("u") == 0);
    return 0;
  }
  CHECK(unlink("u/" NIHON) == 0 && getcwd(here, sizeof here));
  for (i = 0; i < NAMES; i++) {
    const char *n = names[i];
    snprintf(path, sizeof path, "u/%s", n);
    CHECK(put(path, O_EXCL, "uni") && has(path, "uni"));
    d = opendir("u"); /* the name on the disk may have its accents apart */
    e = readdir(d);
    snprintf(want, sizeof want, "u/%s", e ? e->d_name : "none");
    CHECK(e && !readdir(d) && has(want, "uni"));
    if (e && strcmp(want, path) != 0)
      printf("%s is listed as %s\n", path, want);
    CHECK(i == NAMES - 1 || strcmp(want, path) == 0);
    closedir(d);
    CHECK(rename(path, "u/short") == 0 && lists("u", "short", &all) == 1 && all == 1);
    CHECK(rename("u/short", path) == 0 && has(want, "uni") && !has("u/short", "uni"));
    CHECK(unlink(want) == 0 && stat(path, &st) < 0 && errno == ENOENT);
    CHECK(mkdir(path, 0755) == 0 && chdir(path) == 0 && getcwd(real, sizeof real) != NULL);
    snprintf(path, sizeof path, "%s/%s", here, want);
    CHECK(strcmp(real, path) == 0 && put("in it", O_EXCL, "uni"));
    snprintf(real, sizeof real, "%s/in it", path);
    CHECK(has(real, "uni") && unlink("in it") == 0 && chdir(here) == 0);
#if defined(__m68k__) /* 7.6.1 finds a folder busy by its full path when a file was deleted in it while it was the current one */
    CHECK(rmdir(want) == 0);
#else
    CHECK(rmdir(path) == 0);
#endif
  }
  /* an accent alone after its letter is the same name */
  CHECK(put("u/r" E_ACUTE "sum" E_ACUTE " with a name of more than 31 characters", O_EXCL, "uni") &&
        has("u/re\xCC\x81sum\x8E with a name of more than 31 characters", "uni") &&
        unlink("u/r\x8Esume\xCC\x81 with a name of more than 31 characters") == 0);
#if defined(__m68k__)
  /* The library's own list of names has 255 bytes for one. */
  for (i = 0; i < 85; i++)
    strcat(many, "\xE2\x84\xA2");
  CHECK(put(many, O_EXCL, "many") && lists("u", many + 2, &all) == 1 && all == 1 && has(many, "many") && unlink(many) == 0);
  strcat(many, "x");
  CHECK(!put(many, O_EXCL, "many") && errno == ENAMETOOLONG && lists("u", "none", &all) == 0 && all == 0);
#else
  /* more than 255 bytes: listed with the File Manager's alias */
  for (i = 0; i < 90; i++)
    strcat(many, "\xE2\x84\xA2");
  CHECK(put(many, O_EXCL, "many") && (d = opendir("u")) != NULL);
  if (d && (e = readdir(d)) != NULL) {
    snprintf(path, sizeof path, "u/%s", e->d_name);
    CHECK(has(path, "many"));
  }
  closedir(d);
  CHECK(unlink(many) == 0);
  /* The File Manager has no alias that works for some of these, which depends
     on the number that the item gets: a name works in all ways, or it is not
     made and nothing stays behind. */
  for (i = 0; i < 7; i++) {
    static const struct {
      const char *before, *part, *after;
      int always, never; /* how often part can be there on any disk, and on none */
    } kinds[] = {{"", "\xE6\x9C\xAC", "", 22, 28}, /* one place in the alias */
                 {"", "\xE3\x81\xB0", "", 11, 14}, /* two */
                 {"", "\xEA\xB0\x81", "", 7, 10}, /* three */
                 {"", "\xC3\x9E", "", 3, 4},      /* seven */
                 {"\xE6\x9C\xAC", "a", "", 21, 27},
                 {"", "\xE6\x9C\xAC", ".txt", 60, 99}, /* an extension: no limit */
                 {"", "\xE6\x9C\xAC", ".sqlite", 15, 21}};
    int n, made, err;
    for (n = 1; n <= 40; n++) {
      char *end = many + 2;
      int k;
      end += sprintf(end, "%s", kinds[i].before);
      for (k = 0; k < n; k++)
        end += sprintf(end, "%s", kinds[i].part);
      sprintf(end, "%s", kinds[i].after);
      errno = 0;
      made = put(many, O_EXCL, "uni");
      if (made ? n >= kinds[i].never : n <= kinds[i].always || errno != ENAMETOOLONG) {
        printf("FAILED %s, kind %d, %d times: %s (errno %d)\n", who, i, n, made ? "made" : "not made", errno);
        failures++;
      }
      if (made) { /* the listed name, which may have its marks apart, is good too */
        d = opendir("u");
        e = d ? readdir(d) : NULL;
        snprintf(path, sizeof path, "u/%s", e ? e->d_name : "none");
        CHECK(e && !readdir(d) && has(path, "uni") && has(many, "uni"));
        if (d)
          closedir(d);
        CHECK(unlink(n & 1 ? path : many) == 0);
      }
      errno = 0;
      CHECK(made ? mkdir(many, 0755) == 0 && rmdir(many) == 0 : mkdir(many, 0755) < 0 && errno == ENAMETOOLONG);
      CHECK(lists("u", "none", &all) == 0 && all == 0 && put("u/short", O_EXCL, "uni"));
      errno = 0;
      err = rename("u/short", many) == 0 ? 0 : errno; /* CHECK sets errno to 0 */
      if (err == 0) {
        CHECK(n < kinds[i].never && has(many, "uni") && unlink(many) == 0);
      } else {
        CHECK(n > kinds[i].always && err == ENAMETOOLONG && has("u/short", "uni") && unlink("u/short") == 0);
      }
      CHECK(lists("u", "none", &all) == 0 && all == 0);
    }
  }
#endif
  CHECK(rmdir("u") == 0);
  return 1;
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
  int i, fd = -1, uni, threads = pthread_create(&t[0], NULL, first, &fd) == 0;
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
  uni = unicode();
  i = failures;
  if (i)
    printf("%d failures\n", i);
  else
    printf("all ok, long names: %s, Unicode names: %s\n", fd < 0 ? "no" : "yes", uni ? "yes" : "no");
  return i != 0;
}
