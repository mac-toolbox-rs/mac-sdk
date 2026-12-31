/* Folder descriptors and the calls that take a folder descriptor
 * (openat, unlinkat, fstatat, fchmodat, mkdirat, renameat, readlinkat,
 * symlinkat, faccessat, linkat, fdopendir, fchdir), and truncate, utimes, utimensat, statvfs, fstatvfs, link and
 * symlink. libc++'s std::filesystem uses them.
 *
 * open() of a folder gives a folder descriptor (O_RDONLY only). The
 * descriptor keeps the full POSIX path of the folder, which
 * __mac_folder_path gives. The *at calls put the path of the folder
 * before a relative name, and then do what the call without "at" does.
 * AT_FDCWD is the current folder. The Mac has no hard links and no
 * symbolic links of its own: symlinkat makes those of link.c.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <utime.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include "macos.h"
#include "mp.h"

#define ATTR_DIR 0x10

/* A folder descriptor cannot be read: a program reads a folder with
   readdir. */
static long dir_read(void *obj, void *buf, size_t n, int nonblock) {
  (void)obj, (void)buf, (void)n, (void)nonblock;
  errno = EISDIR;
  return -1;
}

/* A folder descriptor cannot be written. */
static long dir_write(void *obj, const void *buf, size_t n, int nonblock) {
  (void)obj, (void)buf, (void)n, (void)nonblock;
  errno = EISDIR;
  return -1;
}

/* A folder descriptor is always ready (for poll and select). */
static short dir_ready(void *obj) {
  (void)obj;
  return 1;
}

/* Releases the path of a folder descriptor. */
static int dir_close(void *obj) {
  free(obj);
  return 0;
}

/* A folder descriptor has no bytes to read (FIONREAD). */
static long dir_nread(void *obj) {
  (void)obj;
  return 0;
}

/* An MP task may use a folder descriptor itself when it makes its own File
   Manager calls (mp.h): the descriptor holds only a path. */
static int dir_direct(void *obj) {
  (void)obj;
  return __mac_mp_fm;
}

static const struct __mac_fd_ops dir_ops = {
  dir_read, dir_write, dir_ready, dir_close, dir_nread, S_IFDIR,
  dir_direct, NULL, NULL, NULL,
};

int __mac_dir_open(const char *path, int flags) {
  CInfoPBRec pb;
  Str255 name;
  char *full;
  int fd;
  OSErr err = __mac_cat_info(path, &pb, name);
  if (err != noErr) {
    errno = __mac_errno(err);
    return -1;
  }
  if (!(pb.dirInfo.ioFlAttrib & ATTR_DIR)) {
    errno = ENOTDIR;
    return -1;
  }
  if ((flags & O_ACCMODE) != O_RDONLY) {
    errno = EISDIR;
    return -1;
  }
  full = __mac_folder_path(pb.dirInfo.ioVRefNum, pb.dirInfo.ioDrDirID, NULL, 0);
  if (!full)
    return -1;
  fd = __mac_fd_new(&dir_ops, full, flags);
  if (fd < 0)
    free(full);
  return fd;
}

/* Takes the folder path of descriptor fd, and keeps it (another thread may
   close fd meanwhile) until __mac_fd_put(*h). Gives NULL with errno set:
   EBADF when fd is not open, ENOTDIR when it is not a folder: a file, a
   pipe, a socket or the console. */
static const char *folder_get(int fd, void **h) {
  const char *dir = __mac_fd_get(fd, &dir_ops, NULL, h);
  if (!dir && errno == ENOTSOCK)
    errno = ENOTDIR;
  return dir;
}

int __mac_folder_fd_path(int fd, char *buf) {
  void *h;
  const char *dir = folder_get(fd, &h);
  if (!dir)
    return -1;
  strcpy(buf, dir);             /* shorter than PATH_MAX: __mac_folder_path made it */
  __mac_fd_put(h);
  return 0;
}

/* Puts in buf the path of name relative to the folder of descriptor
   dirfd: name itself for AT_FDCWD or a full path ("/..."), else the
   folder's path, "/" and name. Gives the path, or NULL with errno set as
   folder_get does. */
static const char *at_path(int dirfd, const char *name, char *buf) {
  const char *dir;
  size_t d, n;
  void *h;
  if (dirfd == AT_FDCWD || name[0] == '/')
    return name;
  dir = folder_get(dirfd, &h);
  if (!dir)
    return NULL;
  d = strlen(dir);
  n = strlen(name);
  if (d + 1 + n >= PATH_MAX) {
    __mac_fd_put(h);
    errno = ENAMETOOLONG;
    return NULL;
  }
  memcpy(buf, dir, d);
  buf[d] = '/';
  memcpy(buf + d + 1, name, n + 1);
  __mac_fd_put(h);
  return buf;
}

/* Opens name relative to the folder of dirfd (see open). */
int openat(int dirfd, const char *name, int flags, ...) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  mode_t mode = 0;
  if (!path)
    return -1;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  return open(path, flags, mode);
}

/* Removes the file name, or with AT_REMOVEDIR the empty folder name,
   relative to the folder of dirfd. */
int unlinkat(int dirfd, const char *name, int flags) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  return (flags & AT_REMOVEDIR) ? rmdir(path) : unlink(path);
}

/* Locks or unlocks the file name relative to the folder of dirfd (see
   chmod). A symbolic link itself has no permissions: with
   AT_SYMLINK_NOFOLLOW nothing happens to it. */
int fchmodat(int dirfd, const char *name, mode_t mode, int flags) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  struct stat st;
  if (!path)
    return -1;
  if (flags & AT_SYMLINK_NOFOLLOW) {
    if (lstat(path, &st) < 0)
      return -1;
    if (S_ISLNK(st.st_mode))
      return 0;
  }
  return chmod(path, mode);
}

/* Describes the item name relative to the folder of dirfd (see stat), with
   AT_SYMLINK_NOFOLLOW as lstat does. */
int fstatat(int dirfd, const char *restrict name, struct stat *restrict st, int flags) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  return flags & AT_SYMLINK_NOFOLLOW ? lstat(path, st) : stat(path, st);
}

/* Makes the folder name relative to the folder of dirfd (see mkdir). */
int mkdirat(int dirfd, const char *name, mode_t mode) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  return mkdir(path, mode);
}

/* Renames or moves an item, each path relative to the folder of its own
   descriptor (see rename). */
int renameat(int fromfd, const char *from, int tofd, const char *to) {
  char fbuf[PATH_MAX], tbuf[PATH_MAX];
  const char *f = at_path(fromfd, from, fbuf), *t;
  if (!f)
    return -1;
  t = at_path(tofd, to, tbuf);
  if (!t)
    return -1;
  return rename(f, t);
}

/* access for an item relative to the folder of dirfd. There is one user, so
   AT_EACCESS changes nothing. */
int faccessat(int dirfd, const char *name, int mode, int flags) {
  char buf[PATH_MAX];
  const char *path;
  if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW)) {
    errno = EINVAL;
    return -1;
  }
  path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  if (flags & AT_SYMLINK_NOFOLLOW) {
    struct stat st;
    if (lstat(path, &st) < 0)
      return -1;
    if (S_ISLNK(st.st_mode))
      return 0;
  }
  return access(path, mode);
}

/* The Mac has no hard links (see link). */
int linkat(int fromfd, const char *from, int tofd, const char *to, int flags) {
  (void)fromfd, (void)tofd, (void)flags;
  return link(from, to);
}

/* The text of a symbolic link relative to the folder of dirfd (link.c). */
ssize_t readlinkat(int dirfd, const char *restrict name, char *restrict out, size_t size) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  return readlink(path, out, size);
}

/* fstat for the descriptor of a folder: what stat says, with the number that
   tells one folder from another. */
int __mac_folder_stat(int fd, struct stat *st) {
  void *h;
  const char *dir = folder_get(fd, &h);
  int r;
  if (!dir)
    return -1;
  r = stat(dir, st);
  __mac_fd_put(h);
  return r;
}

/* Makes the folder of descriptor fd the current folder (see chdir). */
int fchdir(int fd) {
  void *h;
  const char *dir = folder_get(fd, &h);
  int r;
  if (!dir)
    return -1;
  r = chdir(dir);
  __mac_fd_put(h);
  return r;
}

/* Starts a listing of the folder of descriptor fd. closedir closes fd. */
DIR *fdopendir(int fd) {
  void *h;
  const char *dir = folder_get(fd, &h);
  DIR *d;
  if (!dir)
    return NULL;
  d = opendir(dir);
  __mac_fd_put(h);
  if (d)
    __mac_dir_set_fd(d, fd);
  return d;
}

/* Sets the length of the file at path. A named pipe has none, and open
   would wait for a reader of it (on an MP task the close after it would
   also be the task's own, which a pipe does not allow). */
int truncate(const char *path, off_t length) {
  CInfoPBRec pb;
  Str255 name;
  int fd, r, e;
  if (__mac_cat_info(path, &pb, name) == noErr && !(pb.hFileInfo.ioFlAttrib & ATTR_DIR) &&
      pb.hFileInfo.ioFlFndrInfo.fdType == 'fifo') {
    errno = EINVAL;
    return -1;
  }
  fd = open(path, O_WRONLY);
  if (fd < 0)
    return -1;
  r = ftruncate(fd, length);
  e = errno;
  close(fd);
  errno = e;
  return r;
}

/* Sets the modification date of the file or folder at path from tv[1],
   or to now when tv is NULL. The Mac keeps no access date, and its dates
   are in seconds. */
int utimes(const char *path, const struct timeval tv[2]) {
  struct utimbuf t;
  if (!tv)
    return utime(path, NULL);
  t.actime = tv[0].tv_sec;
  t.modtime = tv[1].tv_sec;
  return utime(path, &t);
}

/* The special times, when sys/stat.h does not have them (as in stat.c). */
#ifndef UTIME_NOW
#define UTIME_NOW ((1L << 30) - 1L)
#define UTIME_OMIT ((1L << 30) - 2L)
#endif

/* stat.c */
int __mac_utime(const char *path, const struct utimbuf *times, int follow);

/* futimens for an item relative to the folder of dirfd. */
int utimensat(int dirfd, const char *name, const struct timespec times[2], int flags) {
  char buf[PATH_MAX];
  const char *path;
  struct utimbuf t;
  int follow = !(flags & AT_SYMLINK_NOFOLLOW);
  if (flags & ~AT_SYMLINK_NOFOLLOW) {
    errno = EINVAL;
    return -1;
  }
  path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  if (!times || times[1].tv_nsec == UTIME_NOW)
    return __mac_utime(path, NULL, follow);
  if (times[1].tv_nsec == UTIME_OMIT)
    return faccessat(AT_FDCWD, path, F_OK, flags);
  t.actime = t.modtime = times[1].tv_sec;
  return __mac_utime(path, &t, follow);
}

/* Gives the size and the free space of volume vref, or the error err when
   that is not noErr. The block size is the volume's allocation block
   size. */
static int vol_stat(OSErr err, short vref, struct statvfs *st) {
  HParamBlockRec vp;
  if (err == noErr) {
    memset(&vp, 0, sizeof vp);
    vp.volumeParam.ioVRefNum = vref;
    err = FMPB(PBHGetVInfoSync, &vp);
  }
  if (err != noErr) {
    errno = __mac_errno(err);
    return -1;
  }
  memset(st, 0, sizeof *st);
  st->f_bsize = st->f_frsize = (unsigned long)vp.volumeParam.ioVAlBlkSiz;
  st->f_blocks = vp.volumeParam.ioVNmAlBlks;
  st->f_bfree = st->f_bavail = vp.volumeParam.ioVFrBlk;
  st->f_files = (fsfilcnt_t)vp.volumeParam.ioVFilCnt +
                (fsfilcnt_t)vp.volumeParam.ioVDirCnt;
  st->f_fsid = (unsigned short)vp.volumeParam.ioVRefNum;
  st->f_namemax = 31;
  if (vp.volumeParam.ioVAtrb & 0x8080)  /* locked by hardware or software */
    st->f_flag |= ST_RDONLY;
  return 0;
}

/* Gives the size and the free space of the volume of path. */
int statvfs(const char *restrict path, struct statvfs *restrict st) {
  CInfoPBRec pb;
  Str255 name;
  OSErr err = __mac_cat_info(path, &pb, name);
  return vol_stat(err, pb.hFileInfo.ioVRefNum, st);
}

/* Gives the size and the free space of the volume of an open file or
   folder. A pipe, a socket or the console is on no volume: EINVAL. */
int fstatvfs(int fd, struct statvfs *st) {
  FCBPBRec fcb;
  Str255 name;
  OSErr err;
  short ref = __mac_fd_ref(fd);
  void *h;
  const char *dir;
  int r;
  if (ref) {
    err = __mac_fcb_info(ref, &fcb, name);
    return vol_stat(err, fcb.ioFCBVRefNum, st);
  }
  dir = folder_get(fd, &h);
  if (!dir) {
    if (errno == ENOTDIR)
      errno = EINVAL;
    return -1;
  }
  r = statvfs(dir, st);
  __mac_fd_put(h);
  return r;
}

/* The Mac has no hard links. */
int link(const char *from, const char *to) {
  (void)from, (void)to;
  errno = ENOTSUP;
  return -1;
}

/* Makes a symbolic link relative to the folder of dirfd (link.c). */
int symlinkat(const char *text, int dirfd, const char *name) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  if (!path)
    return -1;
  return symlink(text, path);
}
