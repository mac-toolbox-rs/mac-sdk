/* Names of more than 31 characters on a 68k Mac (runtime/libc/longname.c), with
 * many that begin alike. Linked with a longname.c built with LONG_NAME_BITS=2,
 * most of those have the same short name at first.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define A "b983be36b73c0788dc9cbcb76cbb80fc7bb057"
#define B "b983be36b73c0788dc9cbcb76cbb80fc7bb058"
#define D "a folder with a rather long name, longer than 31"
static int bad;
#define CHECK(x) do { errno = 0; if (!(x)) { bad++; printf("line %d: %s (%s)\n", __LINE__, #x, strerror(errno)); } } while (0)
static int make(const char *p, const char *s) {
  int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0666);
  return fd >= 0 && write(fd, s, strlen(s)) == (int)strlen(s) && close(fd) == 0;
}
static int has(const char *p, const char *s) {
  char b[40] = "";
  int fd = open(p, O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, b, 39);
  close(fd);
  return n == (int)strlen(s) && !strcmp(b, s);
}
static int count(const char *dir, const char *name, int *all) {
  DIR *d = opendir(dir);
  struct dirent *e;
  int n = 0;
  *all = 0;
  while (d && (e = readdir(d)))
    if (e->d_name[0] != '.')
      ++*all, n += !strcmp(e->d_name, name);
  closedir(d);
  return n;
}
int main(void) {
  int all;
  unsigned i;
  char cwd[600];
  struct stat st;
  mkdir("lntest", 0777);
  CHECK(chdir("lntest") == 0);
  CHECK(make(A, "a") && make("./" B, "b"));
  CHECK(!make(A, "x") && errno == EEXIST);
  CHECK(has(A, "a") && has("../lntest/" B, "b"));
  CHECK(count(".", A, &all) == 1 && all == 2 && count(".", B, &all) == 1);
  CHECK(mkdir(D, 0777) == 0 && mkdir(D, 0777) < 0 && errno == EEXIST);
  CHECK(make("short", "s") && rename("short", D "/" A) == 0);
  CHECK(has(D "/" A, "s") && count(D, A, &all) == 1 && all == 1);
  CHECK(rename(D "/" A, D "/" B) == 0 && has(D "/" B, "s") && stat(D "/" A, &st) < 0);
  CHECK(rename(D "/" B, A) == 0 && has(A, "s"));
  CHECK(chdir(D) == 0 && getcwd(cwd, sizeof cwd) && strstr(cwd, "/lntest/" D) && has("../" B, "b") && chdir("..") == 0);
  CHECK(rename(A, "short") == 0 && has("short", "s") && count(".", "short", &all) == 1 && all == 3);
  CHECK(unlink("short") == 0 && unlink(B) == 0 && unlink(B) < 0 && errno == ENOENT);
  CHECK(mkdir("empty", 0777) == 0 && rename(D, "empty") == 0 && stat(D, &st) < 0);
  CHECK(rmdir("empty") == 0);
  CHECK(count(".", "x", &all) == 0 && all == 0);
  for (i = 0; i < 40; i++) {
    sprintf(cwd, "librustc_std_workspace_core-%08x.rlib", i * 2654435761u);
    CHECK(make(cwd, cwd + 28));
  }
  for (i = 0; i < 40; i++) {
    sprintf(cwd, "librustc_std_workspace_core-%08x.rlib", i * 2654435761u);
    CHECK(has(cwd, cwd + 28) && count(".", cwd, &all) == 1 && all == 40);
  }
  CHECK(!has("librustc_std_workspace_core-none0000.rlib", "x"));
  for (i = 0; i < 40; i++) {
    sprintf(cwd, "librustc_std_workspace_core-%08x.rlib", i * 2654435761u);
    CHECK(unlink(cwd) == 0 && unlink(cwd) < 0);
  }
  CHECK(chdir("..") == 0 && rmdir("lntest") == 0);
  printf("longname: %s\n", bad ? "FAILED" : "ok");
  return bad != 0;
}
