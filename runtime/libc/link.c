/* Symbolic links: symlink, readlink, and __mac_follow, through which every
 * call with a path finds what a link names.
 *
 * Mac OS 9 has none of its own. One is kept here as Mac OS X keeps it on HFS
 * and HFS Plus disks: a file of type 'slnk' and creator 'rhap' with the text of
 * the link, a POSIX path, in its data fork. (An alias of the Finder is
 * something else, which stays a file: it needs its target to exist, and names
 * it by its number, so that it would still name an item that was moved away.)
 *
 * The File Manager does not follow such a file. A path without links costs
 * little more than before: only when nothing is found at it, or a link is, the
 * parts before are looked at.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>
#include "macos.h"
#include "mp.h"

#define MOST_LINKS 32

enum kind { NOTHING, ITEM, LINK };

/* What is at a path, without following a link that it names. It does not wait
   for a rename (mp.h), since rename itself asks. */
static enum kind kind_of(const char *path) {
  CInfoPBRec pb;
  Str255 name;
  if (__mac_is_root(path))
    return ITEM;
  if (__mac_path_for(path, name, MAC_PATH_RENAME | MAC_PATH_PLAIN) < 0)
    return errno == ENOENT ? NOTHING : ITEM; /* the call itself finds out */
  if (!name[0])
    return ITEM;                /* the current folder */
  memset(&pb, 0, sizeof pb);
  pb.hFileInfo.ioNamePtr = name;
  __mac_cwd(&pb.hFileInfo.ioVRefNum, &pb.hFileInfo.ioDirID);
  if (FMPB(PBGetCatInfoSync, &pb) != noErr)
    return NOTHING;
  return !(pb.hFileInfo.ioFlAttrib & 0x10) && IS_LINK(pb.hFileInfo.ioFlFndrInfo) ? LINK : ITEM;
}

/* Reads the text of the link at path into buf: its length, or -1. */
static long text_of(const char *path, char *buf, size_t size) {
  HParamBlockRec pb;
  ParamBlockRec io;
  Str255 name;
  OSErr err;
  if (__mac_path_for(path, name, MAC_PATH_RENAME | MAC_PATH_PLAIN) < 0)
    return -1;
  memset(&pb, 0, sizeof pb);
  pb.ioParam.ioNamePtr = name;
  pb.ioParam.ioPermssn = fsRdPerm;
  __mac_cwd(&pb.fileParam.ioVRefNum, &pb.fileParam.ioDirID);
  err = FMPB(PBHOpenDFSync, &pb);
  if (err == paramErr) { /* an older system; the name may not begin with a period there */
    pb.fileParam.ioFVersNum = 0;
    err = FMPB(PBHOpenSync, &pb);
  }
  if (err == noErr) {
    memset(&io, 0, sizeof io);
    io.ioParam.ioRefNum = pb.ioParam.ioRefNum;
    io.ioParam.ioBuffer = buf;
    io.ioParam.ioReqCount = (long)size;
    io.ioParam.ioPosMode = fsFromStart;
    err = FMPB(PBReadSync, &io);
    if (err == eofErr)
      err = noErr;
    size = (size_t)io.ioParam.ioActCount;
    memset(&io, 0, sizeof io);
    io.ioParam.ioRefNum = pb.ioParam.ioRefNum;
    FMPB(PBCloseSync, &io);
  }
  if (err != noErr) {
    errno = __mac_errno(err);
    return -1;
  }
  return (long)size;
}

/* The length of path[0..n] without its last part, and without the "/" in front
   of that when more than the first is there. */
static size_t folder_of(const char *path, size_t n) {
  while (n && path[n - 1] == '/')
    n--;
  while (n && path[n - 1] != '/')
    n--;
  while (n > 1 && path[n - 1] == '/')
    n--;
  return n;
}

/* The same as __mac_follow, for a path that has a link: missing says that
   nothing is at it, so that one of its folders may be one. */
static __attribute__((noinline)) const char *replace(const char *path, char *buf, int follow, int missing) {
  char part[PATH_MAX], text[PATH_MAX];
  int links = 0, saved = errno;
  size_t n = strlen(path), cut = n;
  long len;
  if (n >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return NULL;
  }
  memmove(buf, path, n + 1);
  path = NULL;                  /* nothing replaced yet */
  for (;;) {
    enum kind k = missing ? NOTHING : kind_of(buf);
    missing = 0;
    memcpy(part, buf, n + 1);
    cut = n;
    if (k == LINK && !follow && n && buf[n - 1] != '/')
      break;
    /* The first part that is not there or a link: those before are folders,
       since the File Manager finds nothing in a link. */
    while (k == NOTHING) {
      cut = folder_of(part, cut);
      if (cut == 0 || (cut == 1 && part[0] == '/'))
        break;
      part[cut] = 0;
      k = kind_of(part);
    }
    if (k != LINK)
      break;
    if (++links > MOST_LINKS) {
      errno = ELOOP;
      return NULL;
    }
    len = text_of(part, text, sizeof text);
    if (len < 0)
      return NULL;
    if (len == 0) {
      errno = ENOENT;
      return NULL;
    }
    {
      size_t keep = cut;        /* the folder of the link, with its "/" */
      while (keep && buf[keep - 1] == '/')
        keep--;
      while (keep && buf[keep - 1] != '/')
        keep--;
      if (text[0] == '/')
        keep = 0;
      if (keep + (size_t)len + (n - cut) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
      }
      memmove(buf + keep + len, buf + cut, n - cut + 1);
      memcpy(buf + keep, text, (size_t)len);
      n = keep + (size_t)len + (n - cut);
      path = buf;
    }
  }
  errno = saved;
  return path ? path : "";
}

const char *__mac_follow(const char *path, char *buf, int follow) {
  const char *now;
  int missing = (follow & LINK_MISSING) != 0;
  enum kind k;
  if (!path[0] || !__mac_has_hfs())
    return path;
  if (strchr(path, ':') && !strchr(path, '/'))
    return path;                /* a Mac path */
  if (!missing) {
    int saved = errno;
    k = kind_of(path);
    errno = saved;
    if (k == ITEM || (k == LINK && !follow && path[strlen(path) - 1] != '/'))
      return path;
    missing = k == NOTHING;
  }
  if (missing && !strchr(path, '/'))
    return path;                /* it has no folder to look at */
  now = replace(path, buf, follow & 1, missing);
  return now && !*now ? path : now;
}

ssize_t readlink(const char *restrict path, char *restrict buf, size_t size) {
  char linked[PATH_MAX], text[PATH_MAX];
  CInfoPBRec pb;
  Str255 name;
  long n;
  OSErr err = __mac_cat_info_link(path, &pb, name);
  if (err != noErr) {
    errno = __mac_errno(err);
    return -1;
  }
  if ((pb.hFileInfo.ioFlAttrib & 0x10) || !IS_LINK(pb.hFileInfo.ioFlFndrInfo)) {
    errno = EINVAL;
    return -1;
  }
  if (!(path = __mac_follow(path, linked, 0)) || (n = text_of(path, text, sizeof text)) < 0)
    return -1;
  if ((size_t)n > size)
    n = (long)size;
  memcpy(buf, text, (size_t)n);
  return n;
}

/* Makes the link at path, with the text as it is: what it names need not exist. */
int symlink(const char *text, const char *path) {
  char linked[PATH_MAX];
  Str255 name;
  size_t n = strlen(text);
  int fd, saved;
  if (!n) {
    errno = ENOENT;
    return -1;
  }
  if (n >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return -1;
  }
  if (!__mac_has_hfs()) {
    errno = ENOTSUP;
    return -1;
  }
  if (!(path = __mac_follow(path, linked, 0)))
    return -1;
  fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
  if (fd < 0)
    return -1;
  if (write(fd, text, n) != (ssize_t)n) {
    saved = errno;
    close(fd);
    unlink(path);
    errno = saved;
    return -1;
  }
  if (close(fd) < 0 || __mac_path_for(path, name, MAC_PATH_FIND | MAC_PATH_PLAIN) < 0)
    return -1;
  __mac_set_type(name, 'slnk', 'rhap');
  return 0;
}
