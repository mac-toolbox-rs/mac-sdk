/* Checks symbolic links (runtime/libc/link.c). tests/run.sh runs it in
 * tools/sim68k.py and tools/simppc.py. The lines are in "links Output";
 * "all ok" is the last.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad;

static void check(const char *what, int ok) {
  int e = errno;
  printf("%s %s\n", ok ? "ok" : "FAILED", what);
  if (!ok)
    printf("  errno %d\n", e), bad++;
  fflush(stdout);
}

static int put(const char *path, const char *text, int flags) {
  int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);
  size_t n = strlen(text);
  if (fd < 0)
    return -1;
  if (write(fd, text, n) != (ssize_t)n)
    n = 0;
  return close(fd) == 0 && n ? 0 : -1;
}

/* Whether the file at path has this text. */
static int has(const char *path, const char *text) {
  char b[64];
  int fd = open(path, O_RDONLY);
  ssize_t n;
  if (fd < 0)
    return 0;
  n = read(fd, b, sizeof b);
  close(fd);
  return n == (ssize_t)strlen(text) && memcmp(b, text, (size_t)n) == 0;
}

static int names(const char *link, const char *text) {
  char b[PATH_MAX];
  ssize_t n = readlink(link, b, sizeof b);
  return n == (ssize_t)strlen(text) && memcmp(b, text, (size_t)n) == 0;
}

int main(void) {
  struct stat st, to;
  char here[PATH_MAX], a[PATH_MAX], b[PATH_MAX];
  DIR *d;
  struct dirent *e;
  int found = 0, i, fd;

  puts("links:");               /* makes the console's file here, not in the folder */
  fflush(stdout);
  mkdir("links", 0755);
  check("a folder to work in", chdir("links") == 0 && getcwd(here, sizeof here) != NULL);
  mkdir("pkg", 0755);
  mkdir("pkg/in", 0755);
  mkdir("bin", 0755);
  check("files", put("pkg/run", "run", O_TRUNC) == 0 && put("pkg/in/f", "f", O_TRUNC) == 0);

  check("symlink to a file", symlink("../pkg/run", "bin/run") == 0 && names("bin/run", "../pkg/run"));
  check("it is there once", symlink("x", "bin/run") < 0 && errno == EEXIST);
  check("read through it", has("bin/run", "run"));
  check("lstat", lstat("bin/run", &st) == 0 && S_ISLNK(st.st_mode) && st.st_size == 10);
  check("stat", stat("bin/run", &st) == 0 && S_ISREG(st.st_mode) && stat("pkg/run", &to) == 0 && st.st_ino == to.st_ino);
  check("write through it", put("bin/run", "RUN!", O_TRUNC) == 0 && has("pkg/run", "RUN!") && names("bin/run", "../pkg/run"));
  check("O_NOFOLLOW", open("bin/run", O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP);
  check("O_EXCL", open("bin/run", O_WRONLY | O_CREAT | O_EXCL, 0644) < 0 && errno == EEXIST);
  check("access and chmod", access("bin/run", R_OK) == 0 && chmod("bin/run", 0755) == 0 && stat("pkg/run", &st) == 0 &&
                                (st.st_mode & 0111));
  check("readlink of others", readlink("pkg/run", a, sizeof a) < 0 && errno == EINVAL && readlink("none", a, sizeof a) < 0 &&
                                  errno == ENOENT);
  check("a short buffer", readlink("bin/run", a, 3) == 3 && memcmp(a, "../", 3) == 0);

  check("symlink to a folder", symlink("pkg", "dir") == 0 && has("dir/run", "RUN!") && has("dir/in/f", "f"));
  check("a file made through it", put("dir/new", "new", O_EXCL) == 0 && has("pkg/new", "new"));
  check("a folder made through it", mkdir("dir/sub", 0755) == 0 && stat("pkg/sub", &st) == 0 && S_ISDIR(st.st_mode));
  check("rename through it", rename("dir/new", "dir/sub/new") == 0 && has("pkg/sub/new", "new"));
  check("unlink and rmdir through it", unlink("dir/sub/new") == 0 && rmdir("dir/sub") == 0 && stat("pkg/sub", &st) < 0);
  check("mkdir at it", mkdir("dir", 0755) < 0 && errno == EEXIST);
  check("rmdir of it", rmdir("dir") < 0 && errno == ENOTDIR && names("dir", "pkg"));
  check("a slash after it", lstat("dir/", &st) == 0 && S_ISDIR(st.st_mode) && lstat("dir", &st) == 0 && S_ISLNK(st.st_mode));
  check("up from it", has("dir/../pkg/run", "RUN!"));
  check("links in links", symlink("../dir/in", "bin/deep") == 0 && has("bin/deep/f", "f") && symlink("bin/deep/f", "far") == 0 &&
                              has("far", "f"));
  check("not there", stat("dir/none", &st) < 0 && errno == ENOENT && stat("dir/none/x", &st) < 0 && errno == ENOENT);

  snprintf(a, sizeof a, "%s/pkg/in", here);
  check("a full path", symlink(a, "full") == 0 && has("full/f", "f"));
  check("realpath", realpath("bin/deep/f", b) != NULL && strncmp(a, b, strlen(a)) == 0 && strcmp(b + strlen(a), "/f") == 0);
  check("chdir", chdir("dir/in") == 0 && getcwd(b, sizeof b) != NULL && strcmp(a, b) == 0 && has("f", "f") && chdir(here) == 0);

  d = opendir("dir");
  while (d && (e = readdir(d)) != NULL)
    found += strcmp(e->d_name, "run") == 0 && e->d_type == DT_REG;
  if (d)
    closedir(d);
  d = opendir(".");
  while (d && (e = readdir(d)) != NULL)
    found += strcmp(e->d_name, "dir") == 0 && e->d_type == DT_LNK;
  if (d)
    closedir(d);
  check("listings", found == 2);

  fd = open("dir", O_RDONLY | O_DIRECTORY);
  check("at calls", fd >= 0 && fstatat(fd, "run", &st, 0) == 0 && S_ISREG(st.st_mode) && symlinkat("run", fd, "l") == 0 &&
                        fstatat(fd, "l", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode) &&
                        readlinkat(fd, "l", b, sizeof b) == 3 && unlinkat(fd, "l", 0) == 0 && has("pkg/run", "RUN!"));
  if (fd >= 0)
    close(fd);

  check("to nothing", symlink("later", "early") == 0 && stat("early", &st) < 0 && errno == ENOENT && lstat("early", &st) == 0);
  check("a file made through that", put("early", "now", 0) == 0 && has("later", "now"));
  check("in a circle", symlink("c2", "c1") == 0 && symlink("c1", "c2") == 0 && stat("c1", &st) < 0 && errno == ELOOP &&
                           open("c1", O_RDONLY) < 0 && errno == ELOOP && lstat("c1", &st) == 0);
  check("rename of it", rename("bin/run", "moved") == 0 && names("moved", "../pkg/run") && has("pkg/run", "RUN!") &&
                            lstat("bin/run", &st) < 0);
  check("rename over it", put("other", "other", 0) == 0 && rename("other", "moved") == 0 && lstat("moved", &st) == 0 &&
                              S_ISREG(st.st_mode) && has("pkg/run", "RUN!"));
  check("no text", symlink("", "empty") < 0 && errno == ENOENT);

  {
    static const char *const files[] = {"bin/deep", "far", "full", "dir", "early", "later", "c1", "c2", "moved", "pkg/in/f", "pkg/run"};
    static const char *const folders[] = {"pkg/in", "pkg", "bin"};
    int gone = 1;
    for (i = 0; i < 11; i++) {
      gone &= unlink(files[i]) == 0;
      if (i == 3)
        gone &= has("pkg/run", "RUN!") && has("pkg/in/f", "f"); /* unlink takes the link alone */
    }
    for (i = 0; i < 3; i++)
      gone &= rmdir(folders[i]) == 0;
    check("deleted", gone && chdir("..") == 0 && rmdir("links") == 0);
  }
  printf(bad ? "%d failed\n" : "all ok\n", bad);
  return bad != 0;
}
