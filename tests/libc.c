/* Checks the C library (runtime/build-libc.sh): stdio to the console and
 * to files, stdin, seeking, rename (also between folders) and remove,
 * stat, fstat, ftruncate, utime, mkdir, rmdir, opendir, getcwd, the
 * POSIX additions (dup, fcntl, pread, pwrite, fsync, access, chmod,
 * futimens, chdir, realpath, mmap, shm_open, poll, ioctl, uname, dlopen
 * and the functions that fail), the folder descriptors (openat,
 * fdopendir, unlinkat, fchmodat), file names in UTF-8 and MacRoman, truncate, utimes and statvfs, malloc, realloc and the aligned allocations, setjmp, qsort, strtod,
 * printf's conversions, the time zone, the fine clock (CLOCK_MONOTONIC
 * and usleep), getentropy and arc4random, static constructors and
 * atexit. It is over 32 KB of 68k code, so tools/macapp.py builds it with
 * -mcmodel=large. tests/run.sh runs the 68k build in tools/sim68k.py
 * --os, which keeps the files in memory, and checks the console output
 * it leaves ("libc-68k Output"): one "ok" line per check, then "all ok".
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <malloc.h>
#include <limits.h>
#include <macfile.h>
#include <macmem.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
int getrusage(int, struct rusage *);   /* declared only with _XOPEN_SOURCE, as the next two */
int getpriority(int, id_t);
int setpriority(int, id_t, int);
#include <sys/utsname.h>
#include <sys/wait.h>
#include <utime.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/timeb.h>
#include <OSUtils.h>

int shm_open(const char *name, int flags, mode_t mode);
int shm_unlink(const char *name);

static int failures;

/* Prints one check's result, and counts the failures. */
static void check(const char *what, int ok) {
  printf("%s %s\n", ok ? "ok" : "FAILED", what);
  if (!ok)
    failures++;
}

/* The ioctl request of the C library (runtime/libc/posix.c). */
#ifndef FIONREAD
#define FIONREAD 0x541B
#endif

/* time.h gives CLOCK_MONOTONIC only with _GNU_SOURCE. */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 4
#endif

/* The sysconf name of the processor count (runtime/libc/posix.c). */
#ifndef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_ONLN 84
#endif

/* Who the user is, and what a program can ask for itself. */
__attribute__((noinline)) static void check_ids(void) {
  check("setuid", setuid(0) == 0 && setegid(0) == 0 && setgid(5) == -1 && errno == EPERM);
  check("priority", setpriority(PRIO_PROCESS, 0, 7) == 0 && getpriority(PRIO_PROCESS, getpid()) == 7 &&
                    getpriority(9, 0) == -1 && errno == EINVAL && setpriority(PRIO_PROCESS, 0, 0) == 0);
  check("getdtablesize", getdtablesize() == sysconf(_SC_OPEN_MAX) && getdtablesize() >= 20);
}

/* Checks the POSIX functions of runtime/libc/fd.c, stat.c, posix.c and
   mman.c. */
static void check_posix(void) {
  char buf[256];
  struct stat st;
  int fd, fd2, n = 0;
  char *m, *m2;
  fd = open("px.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
  check("open rdwr", fd >= 3 && write(fd, "abcdefgh", 8) == 8);
  fd2 = dup(fd);
  check("dup", fd2 > fd && lseek(fd2, 0, SEEK_CUR) == 8);
  check("pread", pread(fd, buf, 3, 2) == 3 && memcmp(buf, "cde", 3) == 0 &&
                     lseek(fd, 0, SEEK_CUR) == 8);
  check("pwrite", pwrite(fd, "XY", 2, 0) == 2 && pread(fd, buf, 3, 0) == 3 &&
                      memcmp(buf, "XYc", 3) == 0);
  check("fcntl", fcntl(fd, F_GETFL) == O_RDWR && fcntl(fd, F_SETFL, O_APPEND) == 0 &&
                     (fcntl(fd, F_GETFL) & O_APPEND) && fcntl(fd, F_SETFL, 0) == 0);
  check("fcntl dupfd", (n = fcntl(fd, F_DUPFD, 20)) >= 20 && close(n) == 0);
  check("close a copy", close(fd2) == 0 && pread(fd, buf, 1, 7) == 1 && buf[0] == 'h');
  /* The resource fork, by the Mac OS X path suffix. */
  fd2 = open("px.txt/..namedfork/rsrc", O_RDWR);
  check("resource fork", fd2 >= 3 && write(fd2, "rsrc", 4) == 4 && lseek(fd2, 0, SEEK_END) == 4 &&
                             pread(fd, buf, 2, 0) == 2 && memcmp(buf, "XY", 2) == 0 &&
                             close(fd2) == 0);
  fd2 = open("px.txt/..namedfork/rsrc", O_RDONLY);
  check("resource fork again", fd2 >= 3 && read(fd2, buf, 8) == 4 && memcmp(buf, "rsrc", 4) == 0 &&
                                   close(fd2) == 0);
  fd2 = open("px.txt/..namedfork/data", O_RDONLY);
  check("data fork by name", fd2 >= 3 && read(fd2, buf, 2) == 2 && memcmp(buf, "XY", 2) == 0 &&
                                 close(fd2) == 0);
  check("fsync", fsync(fd) == 0);
  check("fchmod", fchmod(fd, 0444) == 0 && access("px.txt", W_OK) != 0 &&
                      fchmod(fd, 0644) == 0 && access("px.txt", W_OK) == 0);
  check("chown", chown("px.txt", 0, 0) == 0 && fchown(fd, 0, 0) == 0 &&
                     chown("none", 0, 0) != 0);
  check("ioctl fionread", lseek(fd, 5, SEEK_SET) == 5 && ioctl(fd, FIONREAD, &n) == 0 &&
                              n == 3);
  check("futimens", futimens(fd, NULL) == 0);
  {
    struct pollfd p[2] = {{fd, POLLIN, 0}, {99, POLLIN, 0}};
    check("poll", poll(p, 2, 0) == 2 && p[0].revents == POLLIN && p[1].revents == POLLNVAL);
  }

  /* A shared writable mapping writes back; a second one shares the block. */
  m = mmap(NULL, 8, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  m2 = mmap(NULL, 4, PROT_READ, MAP_SHARED, fd, 4);
  check("mmap file", m != MAP_FAILED && memcmp(m, "XYcdefgh", 8) == 0 && m2 == m + 4);
  m[1] = 'Z';
  check("msync", msync(m, 8, MS_SYNC) == 0 && pread(fd, buf, 2, 0) == 2 &&
                     memcmp(buf, "XZ", 2) == 0);
  m[2] = 'Q';
  check("munmap", munmap(m2, 4) == 0 && munmap(m, 8) == 0 && pread(fd, buf, 3, 0) == 3 &&
                      memcmp(buf, "XZQ", 3) == 0 && munmap(m, 8) != 0);
  /* A mapping that is not written back does not hold a descriptor: more of
     them than there are descriptors, and the file can still be opened. A
     writable one shares the block of a read-only one, and writes back. */
  {
    char *maps[40];
    int i, good = 1, more;
    for (i = 0; i < 40; i++) {
      maps[i] = mmap(NULL, 8, PROT_READ, i & 1 ? MAP_SHARED : MAP_PRIVATE, fd, 0);
      good &= maps[i] != MAP_FAILED && memcmp(maps[i], "XZQ", 3) == 0;
    }
    more = dup(fd);
    check("mmap 40", good && more >= 0 && close(more) == 0 && maps[1] == maps[3] && maps[0] != maps[1]);
    m = mmap(NULL, 8, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    m[2] = 'R';
    check("mmap to write", m == maps[1] && msync(m, 8, MS_SYNC) == 0 && pread(fd, buf, 3, 0) == 3 &&
                               memcmp(buf, "XZR", 3) == 0 && maps[0][2] == 'Q');
    m[2] = 'Q';
    good = munmap(m, 8) == 0;
    for (i = 0; i < 40; i++)
      good &= munmap(maps[i], 8) == 0;
    check("munmap 40", good && pread(fd, buf, 3, 0) == 3 && memcmp(buf, "XZQ", 3) == 0);
  }
  close(fd);
  m = mmap(NULL, 1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap anonymous", m != MAP_FAILED && m[0] == 0 && m[999] == 0 &&
                              !((uintptr_t)m & 15));
  m[10] = 1;
  check("mmap fixed", mmap(m, 100, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == m &&
                          m[10] == 0 && mprotect(m, 1000, PROT_READ) == 0 &&
                          munmap(m, 1000) == 0);
  /* in parts: what is left stays */
  m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  m[2000] = 'k';
  check("munmap parts", munmap(m, 1024) == 0 && munmap(m + 3072, 1024) == 0 && munmap(m, 1024) == 0 && m[2000] == 'k' &&
                            msync(m + 1024, 16, MS_SYNC) == 0 && munmap(m + 1024, 2048) == 0 &&
                            munmap(m + 1024, 16) == -1 && errno == EINVAL);
  fd = shm_open("/region", O_RDWR | O_CREAT, 0600);
  check("shm_open", fd >= 3 && ftruncate(fd, 16) == 0 && close(fd) == 0 &&
                        (fd = shm_open("/region", O_RDWR, 0)) >= 3 && close(fd) == 0 &&
                        shm_unlink("/region") == 0 && shm_open("/region", O_RDWR, 0) < 0);

  check("access", access("px.txt", F_OK) == 0 && access("none", F_OK) != 0 && errno == ENOENT);
  check("chmod", chmod("px.txt", 0444) == 0 && access("px.txt", W_OK) != 0 &&
                     errno == EACCES && stat("px.txt", &st) == 0 && !(st.st_mode & 0200) &&
                     chmod("px.txt", 0644) == 0 && access("px.txt", W_OK) == 0);
  check("chmod +x", stat("px.txt", &st) == 0 && !(st.st_mode & 0111) && chmod("px.txt", 0755) == 0 &&
                        stat("px.txt", &st) == 0 && (st.st_mode & 0777) == 0755 && chmod("px.txt", 0555) == 0 &&
                        chmod("px.txt", 0444) == 0 && stat("px.txt", &st) == 0 && (st.st_mode & 0777) == 0444 &&
                        chmod("px.txt", 0644) == 0 && stat("px.txt", &st) == 0 && (st.st_mode & 0777) == 0644);
  {
    int xf = open("run.sh", O_WRONLY | O_CREAT | O_EXCL, 0755);
    check("a new file to run", xf >= 0 && fstat(xf, &st) == 0 && (st.st_mode & 0111) && fchmod(xf, 0600) == 0 &&
                                   fstat(xf, &st) == 0 && !(st.st_mode & 0111) && fchmod(xf, 0700) == 0 &&
                                   stat("run.sh", &st) == 0 && (st.st_mode & 0111) && close(xf) == 0 &&
                                   unlink("run.sh") == 0);
  }
  check("realpath", realpath("px.txt", buf) && buf[0] == '/' &&
                        strcmp(buf + strlen(buf) - 7, "/px.txt") == 0);
  {
    char cwd[256], *r = realpath(".", NULL);
    check("realpath dots", r && getcwd(cwd, sizeof cwd) && strcmp(r, cwd) == 0);
    free(r);
  }
  check("readlink", readlink("px.txt", buf, sizeof buf) < 0 && errno == EINVAL);
  check("chdir", chdir(".") == 0 && chdir("px.txt") != 0 && errno == ENOTDIR);
  remove("px.txt");
  {
    struct utsname u;
    check("uname", uname(&u) == 0 && strcmp(u.sysname, "MacOS") == 0 &&
                       gethostname(buf, sizeof buf) == 0 && getuid() == 0);
  }
  check("sysconf", sysconf(_SC_NPROCESSORS_ONLN) == 1 && sysconf(_SC_PAGESIZE) > 0);
  check("dlopen", dlopen(NULL, RTLD_NOW) != NULL && dlopen("lib", RTLD_NOW) == NULL &&
                      dlerror() != NULL && dlerror() == NULL);
  {
    int fds[2];
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    check("sigaction", sigaction(SIGPIPE, &sa, &old) == 0 && old.sa_handler == SIG_DFL &&
                           sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_IGN);
    check("pipe", pipe(fds) == 0 && close(fds[0]) == 0 && close(fds[1]) == 0);
    check("no groups", getgroups(0, NULL) == 0);
    check("getppid, getpgrp, getpgid", getppid() == 1 && getpgrp() == getpid() && getpgid(0) == getpid());
    check("lchown", lchown("no such file", 0, 0) < 0 && errno == ENOENT);
    check("waitpid fails", waitpid(1, NULL, 0) < 0 && errno == ECHILD);
  }
  {
    char *p = malloc(40);
    check("malloc_usable_size", p && malloc_usable_size(p) >= 40);
    free(p);
  }
}

/* faccessat and linkat, with the file that check_at made. */
__attribute__((noinline)) static void check_more_at(int dfd) {
  check("faccessat", faccessat(dfd, "f.txt", R_OK, 0) == 0 && faccessat(dfd, "none", F_OK, AT_EACCESS) < 0 &&
                     errno == ENOENT && faccessat(dfd, "f.txt", R_OK, 0x4000) < 0 && errno == EINVAL);
  {
    struct stat st;
    struct timespec ts[2] = {{5, 0}, {1000000001, 0}}, omit[2] = {{0, 0}, {0, (1L << 30) - 2}};
    check("utimensat", utimensat(dfd, "f.txt", ts, 0) == 0 && utimensat(dfd, "f.txt", omit, 0) == 0 &&
                           fstatat(dfd, "f.txt", &st, 0) == 0 && st.st_mtime == 1000000001 &&
                           utimensat(dfd, "none", NULL, 0) < 0 && errno == ENOENT);
  }
  check("fdatasync", fdatasync(dfd) == fsync(dfd) && fdatasync(-1) < 0 && errno == EBADF);
  check("linkat", linkat(dfd, "f.txt", dfd, "g.txt", 0) < 0 && errno == ENOTSUP);
}

/* Checks the folder descriptors and the calls of runtime/libc/at.c. */
static void check_at(void) {
  struct stat st;
  struct statvfs vfs;
  struct timeval tv[2] = {{1000000000, 0}, {1000000000, 0}};
  struct dirent *e;
  DIR *d;
  int dfd, fd, n = 0;
  check("at: mkdir", mkdir("atdir", 0755) == 0);
  dfd = open("atdir", O_RDONLY | O_DIRECTORY);
  {
    struct stat by_name, up;
    int pfd = open(".", O_RDONLY | O_DIRECTORY);
    check("fstat tells folders apart", fstat(dfd, &st) == 0 && stat("atdir", &by_name) == 0 && fstat(pfd, &up) == 0 &&
                                           st.st_ino == by_name.st_ino && st.st_ino != 0 && st.st_dev == by_name.st_dev &&
                                           up.st_ino != st.st_ino && close(pfd) == 0);
  }
  check("open folder", dfd >= 3 && fstat(dfd, &st) == 0 && S_ISDIR(st.st_mode) &&
                           read(dfd, &n, 1) < 0 && errno == EISDIR);
  check("a new file with a folder's name", open("atdir", O_CREAT | O_EXCL | O_WRONLY, 0644) < 0 && errno == EEXIST);
  {
    int f = open("atdir/seek", O_CREAT | O_RDWR | O_TRUNC, 0644);
    char c = 1;
    check("lseek past the end", f >= 3 && write(f, "abc", 3) == 3 && lseek(f, 1000, SEEK_SET) == 1000 && read(f, &c, 1) == 0 &&
                                    fstat(f, &st) == 0 && st.st_size == 3);
    check("a write there", write(f, "z", 1) == 1 && fstat(f, &st) == 0 && st.st_size == 1001 &&
                               pread(f, &c, 1, 1000) == 1 && c == 'z');
    check("seek: done", close(f) == 0 && unlink("atdir/seek") == 0);
  }
  {
    /* "> stamp" on an empty file writes its date; without O_TRUNC it stays */
    int f = open("atdir/stamp", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    check("stamp: an old date", f >= 3 && close(f) == 0 && utimes("atdir/stamp", tv) == 0 &&
                                    stat("atdir/stamp", &st) == 0 && st.st_mtime == 1000000000);
    f = open("atdir/stamp", O_WRONLY);
    check("stamp: open leaves it", f >= 3 && close(f) == 0 && stat("atdir/stamp", &st) == 0 && st.st_mtime == 1000000000);
    f = open("atdir/stamp", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    check("stamp: emptied again", f >= 3 && close(f) == 0 && stat("atdir/stamp", &st) == 0 && st.st_mtime != 1000000000 &&
                                      st.st_size == 0);
    {
      /* the library's date is never older than one that the Mac gave before */
      struct stat mac;
      int i, older = 0;
      for (i = 0; i < 30; i++) {
        f = open("atdir/mac", O_CREAT | O_WRONLY | O_TRUNC, 0644);
        older += write(f, "x", 1) != 1 || close(f) != 0 || stat("atdir/mac", &mac) != 0;
        close(open("atdir/stamp", O_WRONLY | O_TRUNC));
        older += stat("atdir/stamp", &st) != 0 || st.st_mtime < mac.st_mtime;
        usleep(37000);
      }
      check("stamp: not older than the Mac's dates", older == 0 && unlink("atdir/mac") == 0 && unlink("atdir/stamp") == 0);
    }
  }
  check("open folder for writing", open("atdir", O_WRONLY) < 0 && errno == EISDIR);
  fd = openat(dfd, "f.txt", O_WRONLY | O_CREAT, 0644);
  check("openat", fd >= 3 && write(fd, "abcdef", 6) == 6 && close(fd) == 0 &&
                      stat("atdir/f.txt", &st) == 0 && st.st_size == 6);
  check_more_at(dfd);
  check("openat O_DIRECTORY of a file",
        openat(dfd, "f.txt", O_RDONLY | O_DIRECTORY) < 0 && errno == ENOTDIR);
  fd = open("atdir/f.txt", O_RDONLY);
  check("openat of a file descriptor", openat(fd, "x", O_RDONLY) < 0 && errno == ENOTDIR &&
                                           close(fd) == 0 && openat(99, "x", O_RDONLY) < 0 &&
                                           errno == EBADF);
  check("fchmodat", fchmodat(dfd, "f.txt", 0444, 0) == 0 && access("atdir/f.txt", W_OK) != 0 &&
                        fchmodat(AT_FDCWD, "atdir/f.txt", 0644, 0) == 0);
  check("truncate", truncate("atdir/f.txt", 2) == 0 && stat("atdir/f.txt", &st) == 0 &&
                        st.st_size == 2);
  check("utimes", utimes("atdir/f.txt", tv) == 0 && stat("atdir/f.txt", &st) == 0 &&
                      st.st_mtime == 1000000000 && utimes("atdir/f.txt", NULL) == 0);
  check("statvfs", statvfs("atdir", &vfs) == 0 && vfs.f_bsize > 0 &&
                       vfs.f_blocks >= vfs.f_bfree && statvfs("none", &vfs) != 0);
  check("link fails", link("atdir/f.txt", "l") < 0 && errno == ENOTSUP);
  /* fdopendir lists the folder of the descriptor, and closedir closes
     the descriptor. */
  fd = dup(dfd);
  d = fdopendir(fd);
  n = 0;
  check("fdopendir", d != NULL);
  while (d && (e = readdir(d)) != NULL)
    n += strcmp(e->d_name, "f.txt") == 0;
  check("fdopendir readdir", n == 1);
  check("lseek of a folder descriptor", lseek(dfd, 0, SEEK_SET) == 0 && lseek(dfd, 5, SEEK_SET) < 0);
  check("closedir closes the descriptor", d && closedir(d) == 0 && fcntl(fd, F_GETFL) < 0);
  check("unlinkat", unlinkat(dfd, "f.txt", 0) == 0 && stat("atdir/f.txt", &st) != 0);
  errno = 0;
  check("unlink of a folder", unlink("atdir") < 0 && errno == EISDIR && unlinkat(AT_FDCWD, "atdir", 0) < 0 && errno == EISDIR &&
                                  mkdir("atdir/full", 0777) == 0 && unlink("atdir") < 0 && errno == EISDIR && rmdir("atdir/full") == 0);
  check("unlinkat AT_REMOVEDIR", unlinkat(AT_FDCWD, "atdir", AT_REMOVEDIR) == 0 &&
                                     stat("atdir", &st) != 0 && close(dfd) == 0);
}

/* The one item of folder dir: 1 when its name is name. */
static int only(const char *dir, const char *name) {
  DIR *d = opendir(dir);
  struct dirent *e = d ? readdir(d) : NULL;
  int ok = e && strcmp(e->d_name, name) == 0 && !readdir(d);
  if (d)
    closedir(d);
  return ok;
}

static int make(const char *path) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
  return fd >= 0 && close(fd) == 0;
}

/* File names are UTF-8 here and MacRoman on the disk. */
__attribute__((noinline)) static void check_names(void) { /* main has its 32 KB of 68k code */
#define TM "\xE2\x84\xA2"
#define E_ACUTE "\xC3\xA9"
  char was[1024], buf[1024], want[1100], name[32 * 2 + 3];
  unsigned char mac[256];
  int made;
  struct stat st;
  int i, bad = 0;
  mkdir("n", 0755);
  check("a name in UTF-8", make("n/QuickDraw" TM " 3D") && only("n", "QuickDraw" TM " 3D"));
  check("the same in MacRoman", stat("n/QuickDraw\xAA 3D", &st) == 0 && S_ISREG(st.st_mode));
  check("its Mac path", mac_pascal_path("n/QuickDraw" TM " 3D", mac) == 0 &&
                            memcmp(mac, "\020:n:QuickDraw\xAA 3D", 17) == 0);
  check("rename to a name in MacRoman", rename("n/QuickDraw" TM " 3D", "n/caf\x8E") == 0 &&
                                            only("n", "caf" E_ACUTE));
  check("a letter and an accent", access("n/cafe\xCC\x81", F_OK) == 0 && access("n/cafe", F_OK) != 0);
  check("rename in UTF-8", rename("n/cafe\xCC\x81", "n/a:b" TM) == 0 && only("n", "a:b" TM) &&
                               unlink("n/a:b" TM) == 0);
  /* a character that is cut off counts as bytes of MacRoman */
  check("half a character", make("n/x\xE2\x84") && only("n", "x\xE2\x80\x9A\xC3\x91") &&
                                unlink("n/x\xE2\x80\x9A\xC3\x91") == 0);
  /* 31 characters, of 62 bytes */
  strcpy(name, "n/");
  for (i = 0; i < 31; i++)
    strcat(name, E_ACUTE);
  check("31 characters", make(name) && only("n", name + 2) && unlink(name) == 0);
  for (i = 0x80; i < 0x100; i++) {      /* every character there and back */
    DIR *d;
    struct dirent *e;
    char raw[] = {'n', '/', (char)i, 0};
    strcpy(name, "n/");
    if (!make(raw) || !(d = opendir("n")))
      break;
    e = readdir(d);
    if (e)
      strcat(name, e->d_name);
    closedir(d);
    if (!e || strlen(name) < 4 || unlink(name) != 0 || access(raw, F_OK) == 0)
      bad++;
  }
  check("all of MacRoman", i == 0x100 && bad == 0);
  /* a folder, its path, and the current folder */
  check("getcwd", getcwd(was, sizeof was) != NULL);
  snprintf(want, sizeof want, "%s/n/" E_ACUTE "t" E_ACUTE, was);
  check("mkdir", mkdir("n/\x8Et" E_ACUTE, 0755) == 0 && only("n", E_ACUTE "t" E_ACUTE));
  check("realpath in UTF-8", realpath("n/\x8Et\x8E", buf) && strcmp(buf, want) == 0);
  check("getcwd in UTF-8", chdir("n/" E_ACUTE "t" E_ACUTE) == 0 && getcwd(buf, sizeof buf) &&
                               strcmp(buf, want) == 0 && chdir(was) == 0);
  check("openat in it", (i = open(want, O_RDONLY)) >= 0 && mkdirat(i, "\xAA", 0755) == 0 &&
                            only(want, TM) && unlinkat(i, TM, AT_REMOVEDIR) == 0 && close(i) == 0);
  check("rmdir in UTF-8", rmdir("n/" E_ACUTE "t" E_ACUTE) == 0);
  /* MacRoman has no such character, and this System no Unicode names */
#define NIHON "\xE6\x97\xA5\xE6\x9C\xAC"
  check("no such name", open("n/" NIHON, O_RDONLY) < 0 && errno == ENOENT &&
                            stat(NIHON, &st) < 0 && errno == ENOENT &&
                            open("n/" NIHON "/a", O_WRONLY | O_CREAT, 0644) < 0 && errno == ENOENT);
  made = open("n/" NIHON, O_WRONLY | O_CREAT, 0644);
  if (made < 0)
    made = 0;
  if (made) { /* 68k: the library keeps the names itself (longname.c) */
    check("a name that MacRoman lacks", close(made) == 0 && only("n", NIHON) && mkdir("n/" NIHON, 0755) < 0 && errno == EEXIST);
    check("rename to it and from it", rename("n/" NIHON, "n/b") == 0 && only("n", "b") && rename("n/b", "n/" NIHON) == 0 &&
                                          only("n", NIHON) && unlink("n/" NIHON) == 0);
  } else {
    check("no such name can be made", open("n/" NIHON, O_WRONLY | O_CREAT, 0644) < 0 && errno == EILSEQ &&
                                          open(NIHON, O_WRONLY | O_CREAT, 0644) < 0 && errno == EILSEQ &&
                                          mkdir("n/" NIHON, 0755) < 0 && errno == EILSEQ);
    check("nor given", make("n/a") && rename("n/a", "n/" NIHON) < 0 && errno == EILSEQ &&
                           rename("n/" NIHON, "n/b") < 0 && errno == ENOENT && only("n", "a") &&
                           unlink("n/a") == 0);
  }
  check("the end of the names", rmdir("n") == 0);
}

/* dup2 onto descriptors 0 to 2, and back to the console from a copy that
   dup made: how a program runs a function with other standard files. */
static void check_redirect(void) {
  char buf[64];
  struct stat st;
  int out = dup(1), err = dup(2), in = dup(0), fd, p[2];
  ssize_t n;
  check("dup of the console", out >= 3 && err > out && in > err && isatty(out) && isatty(in) &&
                                  fstat(out, &st) == 0 && S_ISCHR(st.st_mode));
  check("a copy of stdin does not write", write(in, "x", 1) < 0 && errno == EBADF);
  check("a copy of stdout does not read", read(out, buf, 1) < 0 && errno == EBADF);
  check("write to a copy of the console", write(out, "copy of stdout\n", 15) == 15);
  check("F_DUPFD of the console", (fd = fcntl(1, F_DUPFD, 20)) >= 20 && isatty(fd) && close(fd) == 0);

  /* stdout and stderr into one file, as "> redir.txt 2>&1". */
  fflush(stdout);
  fd = open("redir.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
  n = dup2(fd, 1) == 1 && dup2(1, 2) == 2 && close(fd) == 0;
  n = n && !isatty(1) && fstat(1, &st) == 0 && S_ISREG(st.st_mode);
  printf("one\n");
  fflush(stdout);
  n = n && write(2, "two\n", 4) == 4 && lseek(1, 0, SEEK_CUR) == 8;
  n = n && dup2(out, 1) == 1 && dup2(err, 2) == 2 && isatty(1) && isatty(2);
  check("dup2 onto stdout and stderr", n);
  check("both wrote to the file", stat("redir.txt", &st) == 0 && st.st_size == 8);

  /* stdin from the file. */
  fd = open("redir.txt", O_RDONLY);
  n = dup2(fd, 0) == 0 && close(fd) == 0 ? read(0, buf, sizeof buf) : -1;
  check("dup2 onto stdin", n == 8 && memcmp(buf, "one\ntwo\n", 8) == 0 && read(0, buf, 1) == 0);
  check("close of stdin gives the console", close(0) == 0 && isatty(0) && close(0) == 0);
  check("the file is closed", remove("redir.txt") == 0);

  /* stdout into a pipe: only the last writer's close ends it. */
  check("pipe", pipe(p) == 0 && dup2(p[1], 1) == 1 && close(p[1]) == 0 && write(1, "piped", 5) == 5 &&
                    dup2(out, 1) == 1 && read(p[0], buf, sizeof buf) == 5 &&
                    read(p[0], buf, sizeof buf) == 0 && close(p[0]) == 0);

  check("dup2 to itself", dup2(1, 1) == 1 && dup2(out, out) == out && dup2(25, 25) < 0 && errno == EBADF);
  check("dup2 of a closed descriptor", dup2(25, 1) < 0 && errno == EBADF && isatty(1));
  check("dup2 out of range", dup2(1, -1) < 0 && errno == EBADF && dup2(1, 1000) < 0 && errno == EBADF);
  check("close of the copies", close(out) == 0 && close(err) == 0 && close(in) == 0 && !isatty(out));
  /* No description is lost: more copies than there are descriptions. */
  for (n = 0; n < 100 && (fd = dup(1)) >= 0 && dup2(fd, 2) == 2 && close(fd) == 0; n++)
    ;
  check("copies in a loop", n == 100 && close(2) == 0);
}

/* The path of an open folder, at2, and of a.txt in it. */
__attribute__((noinline)) static void check_getpath(int dfd, int fd) {
  static char of[PATH_MAX], real[PATH_MAX];
  check("F_GETPATH of a file", fcntl(fd, F_GETPATH, of) == 0 && realpath("at2/a.txt", real) && strcmp(of, real) == 0);
  check("F_GETPATH of a folder", fcntl(dfd, F_GETPATH, of) == 0 && realpath("at2", real) && strcmp(of, real) == 0);
  check("F_GETPATH of the console", fcntl(1, F_GETPATH, of) < 0 && errno == EBADF && fcntl(25, F_GETPATH, of) < 0 &&
                                        errno == EBADF);
}

/* The other calls that take a folder descriptor, and the calls about
   terminals and permissions that a Unix program expects. */
static void check_at2(void) {
  struct statvfs v1, v2;
  struct stat st;
  char was[256], now[256], buf[16];
  int dfd, fd;
  mkdir("at2", 0755);
  dfd = open("at2", O_RDONLY | O_DIRECTORY);
  check("mkdirat", mkdirat(dfd, "in", 0755) == 0 && stat("at2/in", &st) == 0 && S_ISDIR(st.st_mode) &&
                       mkdirat(dfd, "in", 0755) < 0 && errno == EEXIST);
  fd = openat(dfd, "a.txt", O_RDWR | O_CREAT, 0644);
  check("fstatvfs", fstatvfs(fd, &v1) == 0 && fstatvfs(dfd, &v2) == 0 && v1.f_bsize > 0 &&
                        v1.f_blocks == v2.f_blocks && v1.f_fsid == v2.f_fsid);
  check("fstatvfs of the console", fstatvfs(1, &v1) < 0 && errno == EINVAL && fstatvfs(25, &v1) < 0 &&
                                       errno == EBADF);
  check_getpath(dfd, fd);
  close(fd);
  check("fstatat", fstatat(dfd, "a.txt", &st, 0) == 0 && S_ISREG(st.st_mode) &&
                       fstatat(dfd, "in", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode) &&
                       fstatat(AT_FDCWD, "at2/a.txt", &st, 0) == 0 && fstatat(dfd, "none", &st, 0) < 0 &&
                       errno == ENOENT);
  check("renameat", renameat(dfd, "a.txt", dfd, "in/b.txt") == 0 && stat("at2/in/b.txt", &st) == 0 &&
                        renameat(dfd, "in/b.txt", AT_FDCWD, "c.txt") == 0 && stat("c.txt", &st) == 0 &&
                        renameat(AT_FDCWD, "c.txt", dfd, "c.txt") == 0);
  check("readlinkat", readlinkat(dfd, "c.txt", buf, sizeof buf) < 0 && errno == EINVAL &&
                          readlinkat(dfd, "none", buf, sizeof buf) < 0 && errno == ENOENT);
  check("symlinkat", symlinkat("c.txt", dfd, "l") == 0 && unlinkat(dfd, "l", 0) == 0);
  check("fchdir", getcwd(was, sizeof was) && fchdir(dfd) == 0 && stat("c.txt", &st) == 0 &&
                      chdir(was) == 0 && getcwd(now, sizeof now) && strcmp(was, now) == 0);
  check("fchdir of the console", fchdir(1) < 0 && errno == ENOTDIR);
  check("clean up", unlinkat(dfd, "c.txt", 0) == 0 && unlinkat(dfd, "in", AT_REMOVEDIR) == 0 &&
                        close(dfd) == 0 && rmdir("at2") == 0);
  check("umask", umask(077) == 022 && umask(022) == 077);
  check("chroot", chroot("/") < 0 && errno == ENOSYS);
  check("no terminals", tcgetpgrp(0) < 0 && errno == ENOTTY && tcsetpgrp(0, 1) < 0 && errno == ENOTTY &&
                            tcgetsid(0) < 0 && errno == ENOTTY && tcsendbreak(0, 0) < 0 && errno == ENOTTY);
  check("ttyname", ttyname_r(1, buf, sizeof buf) == ENODEV && ttyname(25) == NULL && errno == ENOTTY);
}

/* Compares two ints, for qsort. */
static int cmp(const void *a, const void *b) {
  return *(const int *)a - *(const int *)b;
}

static volatile int constructed;   /* volatile: clang may not fold the constructor away */
__attribute__((constructor)) static void construct(void) { constructed = 42; }

/* The last line of the output, from an atexit function: tests/run.sh looks
   for "all ok", so a program whose atexit functions do not run fails. */
static void report(void) { printf(failures ? "FAILED\n" : "all ok\n"); }

int main(int argc, char **argv) {
  char buf[64];
  FILE *f;
  int v[5] = {5, 3, 4, 1, 2}, i, n;
  char *p;
  jmp_buf env;
  volatile int jumped = 0;

  /* the name, which tests/run.sh gives a character that is not ASCII */
  check("argv", argc == 1 && strncmp(argv[0], "libc", 4) == 0 && !strchr(argv[0], '\xAA'));
  check("constructor", constructed == 42);

  snprintf(buf, sizeof buf, "%d|%5.2f|%-4s|%x|%ld", -12, 3.14159, "ab", 255u,
           123456789L);
  check("printf", strcmp(buf, "-12| 3.14|ab  |ff|123456789") == 0);
  check("strtod", strtod("2.5e3", NULL) == 2500.0 && atoi("-77") == -77);

  f = fopen("data.txt", "w");
  check("fopen w", f != NULL);
  fprintf(f, "line one\nline %d\n", 2);
  check("fclose", fclose(f) == 0);
  f = fopen("data.txt", "r");
  check("fgets", f && fgets(buf, sizeof buf, f) && strcmp(buf, "line one\n") == 0 &&
                     fgets(buf, sizeof buf, f) && strcmp(buf, "line 2\n") == 0 &&
                     !fgets(buf, sizeof buf, f));
  check("fseek", fseek(f, 5, SEEK_SET) == 0 && fgetc(f) == 'o' && ftell(f) == 6);
  fclose(f);
  f = fopen("data.txt", "a");
  fputs("three\n", f);
  fclose(f);
  f = fopen("data.txt", "rb");
  n = (int)fread(buf, 1, sizeof buf, f);
  fclose(f);
  check("append", n == 22 && memcmp(buf + 16, "three\n", 6) == 0);
  check("rename", rename("data.txt", "moved.txt") == 0 && !fopen("data.txt", "r"));
  check("enoent", fopen("nothing", "r") == NULL && errno == ENOENT);
  check("remove", remove("moved.txt") == 0 && remove("moved.txt") != 0);
  mkdir("sub", 0755);
  f = fopen("sub/a.txt", "w");
  fputs("moved\n", f);
  fclose(f);
  fclose(fopen("sub/keep.txt", "w"));
  check("rename out of a folder", rename("sub/a.txt", "b.txt") == 0 &&
                                      !fopen("sub/a.txt", "r") && (f = fopen("b.txt", "r")) &&
                                      fgets(buf, sizeof buf, f) && strcmp(buf, "moved\n") == 0);
  fclose(f);
  check("rename into a folder", rename("b.txt", "sub/c.txt") == 0 && !fopen("b.txt", "r") &&
                                    (f = fopen("sub/c.txt", "r")) != NULL);
  fclose(f);
  /* A rename that fails, or that changes nothing, deletes nothing. */
  check("rename to itself", rename("sub/c.txt", "sub/c.txt") == 0 &&
                                (f = fopen("sub/c.txt", "r")) != NULL &&
                                fgets(buf, sizeof buf, f) && strcmp(buf, "moved\n") == 0);
  fclose(f);
  check("rename of a missing file", rename("none.txt", "sub/c.txt") != 0 && errno == ENOENT &&
                                        rename("sub/none.txt", "sub/c.txt") != 0 &&
                                        errno == ENOENT && access("sub/c.txt", F_OK) == 0);
  fclose(fopen("d.txt", "w"));
  check("rename replaces", rename("sub/c.txt", "d.txt") == 0 && access("sub/c.txt", F_OK) != 0 &&
                               (f = fopen("d.txt", "r")) != NULL &&
                               fgets(buf, sizeof buf, f) && strcmp(buf, "moved\n") == 0);
  fclose(f);
  remove("d.txt");
  remove("sub/keep.txt");
  {
    struct stat st;
    struct utimbuf ut = {1000000000, 1000000000};   /* September 2001 */
    struct dirent *e;
    DIR *d;
    int seen = 0, fd;
    check("mkdir", mkdir("dir", 0755) == 0 && mkdir("dir", 0755) != 0 && errno == EEXIST);
    check("stat folder", stat("dir", &st) == 0 && S_ISDIR(st.st_mode));
    f = fopen("dir/one.txt", "w");
    fputs("12345", f);
    fclose(f);
    fclose(fopen("dir/two.txt", "w"));
    check("stat file", stat("dir/one.txt", &st) == 0 && S_ISREG(st.st_mode) &&
                           st.st_size == 5 && st.st_mtime > 1700000000);
    check("stat enoent", stat("dir/none", &st) != 0 && errno == ENOENT);
    check("utime", utime("dir/one.txt", &ut) == 0 && stat("dir/one.txt", &st) == 0 &&
                       st.st_mtime == 1000000000);
    f = fopen("dir/one.txt", "r+");
    fd = fileno(f);
    check("fstat", fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 5);
    check("ftruncate", ftruncate(fd, 2) == 0 && fstat(fd, &st) == 0 && st.st_size == 2);
    fclose(f);
    d = opendir("dir");
    check("opendir", d != NULL);
    while (d && (e = readdir(d)) != NULL)
      seen |= strcmp(e->d_name, "one.txt") == 0 ? 1 : strcmp(e->d_name, "two.txt") == 0 ? 2 : 4;
    check("readdir", seen == 3);
    if (d)
      closedir(d);
    d = opendir("/");
    seen = 0;
    while (d && (e = readdir(d)) != NULL)
      seen += strcmp(e->d_name, "Sim") == 0 && e->d_type == DT_DIR ? 1 : 8;
    check("readdir of the volumes", seen == 1);
    if (d)
      closedir(d);
    {
      /* "/" as the current folder: its items are the volumes. */
      char was[1024], full[1100], buf2[1024];
      check("stat /", stat("/", &st) == 0 && S_ISDIR(st.st_mode) && st.st_ino == 1);
      check("getcwd before", getcwd(was, sizeof was) != NULL);
      snprintf(full, sizeof full, "%s/dir/one.txt", was);
      check("chdir /", chdir("/") == 0 && getcwd(buf2, sizeof buf2) && strcmp(buf2, "/") == 0);
      check("relative in /", stat(full + 1, &st) == 0 && st.st_size == 2);
      check("a volume in /", stat("Sim", &st) == 0 && S_ISDIR(st.st_mode));
      check("not in /", stat("dir", &st) != 0 && errno == ENOENT);
      check("open in /", (fd = open(full + 1, O_RDONLY)) >= 0 && close(fd) == 0);
      check(". and .. in /", stat(".", &st) == 0 && st.st_ino == 1 && stat("..", &st) == 0 &&
                                 st.st_ino == 1 && stat("../Sim/..", &st) == 0 && st.st_ino == 1);
      d = opendir(".");
      seen = 0;
      while (d && (e = readdir(d)) != NULL)
        seen += strcmp(e->d_name, "Sim") == 0 ? 1 : 8;
      check("readdir of . in /", seen == 1);
      if (d)
        closedir(d);
      check("realpath in /", realpath("Sim/..", buf2) && strcmp(buf2, "/") == 0 &&
                                 realpath("Sim", buf2) && strcmp(buf2, "/Sim") == 0);
      check("/ stays", mkdir("/", 0777) < 0 && errno == EEXIST && rmdir("/") < 0 && errno == EBUSY &&
                           unlink("/") < 0 && rename("/", "x") < 0 && open("/", O_WRONLY) < 0);
      check("chdir to a volume", chdir("Sim") == 0 && getcwd(buf2, sizeof buf2) && strcmp(buf2, "/Sim") == 0);
      check(".. of a volume", stat("..", &st) == 0 && st.st_ino == 1 && chdir("..") == 0 &&
                                  getcwd(buf2, sizeof buf2) && strcmp(buf2, "/") == 0);
      check("chdir back", chdir(was) == 0 && getcwd(buf2, sizeof buf2) && strcmp(buf2, was) == 0 &&
                              stat("dir/one.txt", &st) == 0);
      check("..", chdir("dir") == 0 && stat("../dir/one.txt", &st) == 0 && chdir("..") == 0 &&
                      getcwd(buf2, sizeof buf2) && strcmp(buf2, was) == 0);
    }
    check("rmdir not empty", rmdir("dir") != 0 && errno == ENOTEMPTY);
    remove("dir/one.txt");
    remove("dir/two.txt");
    check("rmdir", rmdir("dir") == 0 && stat("dir", &st) != 0);
    check_names();
    {
      char tmpl[] = "tmpXXXXXX";
      check("mkdtemp", mkdtemp(tmpl) == tmpl && strncmp(tmpl, "tmp", 3) == 0 &&
                           strchr(tmpl, 'X') == NULL && stat(tmpl, &st) == 0 &&
                           S_ISDIR(st.st_mode) && rmdir(tmpl) == 0);
    }
    check("getcwd", getcwd(buf, sizeof buf) != NULL && buf[0] == '/');
    printf("cwd %s\n", buf);
  }
  check_ids();
  check_posix();
  {
    struct rlimit rl;
    struct rusage r0, r1;
    check("getrlimit", getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur == RLIM_INFINITY &&
                           setrlimit(RLIMIT_CORE, &rl) == 0 && getrlimit(-1, &rl) < 0 &&
                           errno == EINVAL);
    check("getrusage", getrusage(RUSAGE_SELF, &r0) == 0 && getrusage(RUSAGE_SELF, &r1) == 0 &&
                           !timercmp(&r1.ru_utime, &r0.ru_utime, <));
    check("getpagesize", getpagesize() == 4096 && alarm(0) == 0);
    check("setsid", setsid() < 0 && errno == EPERM);
    check("sigaltstack", sigaltstack(NULL, NULL) < 0 && errno == ENOSYS);
  }
  check_at();
  check_at2();
  check_redirect();
  /* tests/run.sh gives the program the input "typed\nline\n". */
  check("stdin", fgets(buf, sizeof buf, stdin) && strcmp(buf, "typed\n") == 0 &&
                     fgets(buf, sizeof buf, stdin) && strcmp(buf, "line\n") == 0 &&
                     !fgets(buf, sizeof buf, stdin));

  p = malloc(100);
  for (i = 0; i < 100; i++)
    p[i] = (char)i;
  p = realloc(p, 5000);
  check("malloc", p && p[99] == 99 && calloc(4, 4) != NULL);
  free(p);

  /* A block larger than the 68k heap of tools/sim68k.py comes from
     temporary memory. */
  {
    size_t big = (size_t)6 << 20;
    char *q = malloc(big);
    int ok = q != NULL && malloc_usable_size(q) >= big;
    if (q) {
      q[0] = 1;
      q[big - 1] = 2;
      ok = ok && realloc(q, big / 2) == q && q[0] == 1;
      free(q);
    }
    q = calloc(1, big);
    ok = ok && q && q[0] == 0 && q[big - 1] == 0;
    free(q);
    check("malloc of a large block", ok);
  }

  /* A block that grows into the free block before it takes only what it
     needs: not all the free memory, which other threads want and which
     counts in peak_live. (Large blocks come from the high end, so the
     second one is below the first.) */
  {
    struct __mac_memory_info before, after;
    size_t n = 70000, k;
    char *hi = malloc(n), *lo = malloc(n), *q;
    int ok = hi && lo;
    __mac_memory_info(&before);
    for (k = 0; ok && k < n; k += 997)   /* a few bytes: the simulators are slow */
      lo[k] = (char)(k * 7);
    q = ok ? realloc(lo, n + 20000) : NULL;
    __mac_memory_info(&after);
    for (k = 0; q && k < n; k += 997)
      ok = ok && q[k] == (char)(k * 7);
    check("realloc into the block before", ok && q &&
          after.peak_live <= (before.live > before.peak_live - 20100 ?
                              before.live + 20100 : before.peak_live));
    free(q ? q : lo);
    free(hi);
  }

  if (setjmp(env) == 0) {
    jumped = 1;
    longjmp(env, 7);
  }
  check("setjmp", jumped == 1);

  qsort(v, 5, sizeof v[0], cmp);
  check("qsort", v[0] == 1 && v[4] == 5);
  {
    void *q = NULL, *bad = NULL;
    size_t three = 3;   /* not a constant, which clang would warn about */
    char *r = aligned_alloc(256, 100);
    check("aligned_alloc", r && !((uintptr_t)r & 255));
    r[99] = 7;
    r = realloc(r, 3000);
    check("realloc aligned", r && r[99] == 7);
    free(r);
    check("posix_memalign", posix_memalign(&q, 64, 10) == 0 && !((uintptr_t)q & 63) &&
                                posix_memalign(&bad, 6, 10) == EINVAL && !bad);
    free(q);
    check("aligned_alloc 3", aligned_alloc(three, 10) == NULL && errno == EINVAL);
  }
  {
    /* tools/sim68k.py --os is a Mac in UTC-8, whose clock is local time. */
    time_t t = time(NULL);
    unsigned long mac;
    struct tm g = *gmtime(&t), l = *localtime(&t);
    GetDateTime(&mac);
    check("time", t > 1700000000);   /* after 2023 */
    check("time zone", (long)(mac - 2082844800UL - (unsigned long)t) / 60 == -480 &&
                           (g.tm_hour - l.tm_hour + 24) % 24 == 8);
    struct timeb tb;
    check("ftime", ftime(&tb) == 0 && tb.time >= t && tb.time <= t + 2 &&
                       tb.millitm < 1000 && tb.timezone == 480 && tb.dstflag == 0);
  }
  {
    /* CLOCK_MONOTONIC steps in microseconds (the simulators' fine clocks
       move tens of microseconds at each call), not in ticks (16.7 ms). */
    struct timespec a, b, res;
    long long d;
    check("clock_gettime monotonic", clock_gettime(CLOCK_MONOTONIC, &a) == 0 &&
                                         clock_gettime(CLOCK_MONOTONIC, &b) == 0);
    d = (long long)(b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec);
    check("monotonic in microseconds", a.tv_sec > 0 && d > 0 && d < 1000000 &&
                                           a.tv_nsec % 1000 == 0 && a.tv_nsec < 1000000000);
    /* usleep waits on the fine clock too, not for whole ticks. */
    check("usleep fine", usleep(300) == 0 && clock_gettime(CLOCK_MONOTONIC, &b) == 0);
    d = (long long)(b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec);
    check("usleep in microseconds", d >= 300000 && d < 5000000);
    check("clock_getres", clock_getres(CLOCK_MONOTONIC, &res) == 0 && res.tv_sec == 0 &&
                              res.tv_nsec == 1000 && clock_getres(99, &res) == -1 &&
                              errno == EINVAL);
  }
  {
    unsigned char e1[40], e2[40], big[257];
    int i, zero = 1, same = 1;
    memset(e1, 0, sizeof e1);
    memset(e2, 0, sizeof e2);
    check("getentropy", getentropy(e1, sizeof e1) == 0 && getentropy(e2, sizeof e2) == 0 &&
                            getentropy(e1, 0) == 0);
    for (i = 0; i < 40; i++) {
      zero &= e1[i] == 0;
      same &= e1[i] == e2[i];
    }
    check("getentropy bytes", !zero && !same);
    errno = 0;
    check("getentropy 257", getentropy(big, sizeof big) == -1 && errno == EIO &&
                                getentropy(big, 256) == 0);
    uint32_t r1 = arc4random(), r2 = arc4random();
    check("arc4random", r1 != r2 && arc4random_uniform(10) < 10);
  }
  fprintf(stderr, "stderr too\n");
  check("atexit", atexit(report) == 0);
  return 0;
}
