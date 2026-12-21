/* Folder descriptors and the calls that take a folder descriptor
 * (openat, unlinkat, fchmodat, fdopendir), and truncate, utimes,
 * statvfs, link and symlink. libc++'s std::filesystem uses them.
 *
 * open() of a folder gives a folder descriptor (O_RDONLY only). The
 * descriptor keeps the full POSIX path of the folder, which
 * __mac_folder_path gives. The *at calls put the path of the folder
 * before a relative name, and then do what the call without "at" does.
 * AT_FDCWD is the current folder. The Mac has no hard links and no
 * symbolic links: link and symlink fail with ENOTSUP.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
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
  dir_direct, NULL, NULL,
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
   chmod). The Mac has no symbolic links, so AT_SYMLINK_NOFOLLOW changes
   nothing. */
int fchmodat(int dirfd, const char *name, mode_t mode, int flags) {
  char buf[PATH_MAX];
  const char *path = at_path(dirfd, name, buf);
  (void)flags;
  if (!path)
    return -1;
  return chmod(path, mode);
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

/* Gives the size and the free space of the volume of path. The block
   size is the volume's allocation block size. */
int statvfs(const char *restrict path, struct statvfs *restrict st) {
  CInfoPBRec pb;
  HParamBlockRec vp;
  Str255 name;
  OSErr err = __mac_cat_info(path, &pb, name);
  if (err == noErr) {
    memset(&vp, 0, sizeof vp);
    vp.volumeParam.ioVRefNum = pb.hFileInfo.ioVRefNum;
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

/* The Mac has no hard links. */
int link(const char *from, const char *to) {
  (void)from, (void)to;
  errno = ENOTSUP;
  return -1;
}

/* The Mac has no symbolic links (an alias is a file that the Finder
   reads, not a link that the File Manager follows). */
int symlink(const char *from, const char *to) {
  (void)from, (void)to;
  errno = ENOTSUP;
  return -1;
}
