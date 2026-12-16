/* opendir, readdir, rewinddir and closedir over the File Manager's
 * indexed GetCatInfo, and getcwd. A "/" in a Mac name is ":" in the POSIX
 * name, as runtime/libc/path.c reads it back.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "macos.h"

#define ATTR_DIR 0x10

/* The DIR fields: fd holds the volume reference number, count the folder's
   directory ID and offset the index of the next item (from 1). */

/* A listing: the DIR, the folder descriptor that closedir closes (from
   fdopendir, else -1), and the value of __mac_dir_changes at the last
   readdir. */
struct mac_dir {
  DIR d;
  int fd;
  unsigned long changes;
};

unsigned long __mac_dir_changes;

/* Starts a listing of the folder at path. */
DIR *opendir(const char *path) {
  CInfoPBRec pb;
  Str255 name;
  struct mac_dir *m;
  DIR *d;
  OSErr err = __mac_cat_info(path, &pb, name);
  if (err != noErr) {
    errno = __mac_errno(err);
    return NULL;
  }
  if (!(pb.dirInfo.ioFlAttrib & ATTR_DIR)) {
    errno = ENOTDIR;
    return NULL;
  }
  m = malloc(sizeof *m);
  if (!m) {
    errno = ENOMEM;
    return NULL;
  }
  memset(m, 0, sizeof *m);
  m->fd = -1;
  m->changes = __mac_dir_changes;
  d = &m->d;
  d->fd = pb.dirInfo.ioVRefNum;
  d->count = (size_t)pb.dirInfo.ioDrDirID;
  d->offset = 1;
  return d;
}

/* Tells if the item that readdir gave last is gone from the folder of
   d. The File Manager lists a folder by index, so when the program
   removes or renames that item (as a recursive removal does), the next
   item takes its index. */
static int last_gone(DIR *d) {
  CInfoPBRec pb;
  Str255 name;
  unsigned i, n = (unsigned)strlen(d->dirent.d_name);
  if (d->offset < 2 || n == 0 || n > 255)
    return 0;
  for (i = 0; i < n; i++)
    name[i + 1] = d->dirent.d_name[i] == ':' ? '/' : (unsigned char)d->dirent.d_name[i];
  name[0] = (unsigned char)n;
  memset(&pb, 0, sizeof pb);
  pb.dirInfo.ioNamePtr = name;
  pb.dirInfo.ioVRefNum = (short)d->fd;
  pb.dirInfo.ioDrDirID = (long)d->count;
  return PBGetCatInfoSync(&pb) == fnfErr;
}

/* Gives the next item of a folder, or NULL at the end. After a removal or
   a rename (unlink, rmdir, rename), it first finds out if the last item
   is gone, and if so reads its index again. */
struct dirent *readdir(DIR *d) {
  struct mac_dir *m = (struct mac_dir *)d;
  CInfoPBRec pb;
  Str255 name;
  unsigned i;
  OSErr err;
  if (m->changes != __mac_dir_changes) {
    m->changes = __mac_dir_changes;
    if (last_gone(d))
      d->offset--;
  }
  memset(&pb, 0, sizeof pb);
  pb.dirInfo.ioNamePtr = name;
  pb.dirInfo.ioVRefNum = (short)d->fd;
  pb.dirInfo.ioFDirIndex = (short)d->offset;
  pb.dirInfo.ioDrDirID = (long)d->count;
  err = PBGetCatInfoSync(&pb);
  if (err == fnfErr)
    return NULL;                /* the end: errno is not changed */
  if (err != noErr) {
    errno = __mac_errno(err);
    return NULL;
  }
  d->offset++;
  for (i = 0; i < name[0]; i++)
    d->dirent.d_name[i] = name[i + 1] == '/' ? ':' : (char)name[i + 1];
  d->dirent.d_name[name[0]] = 0;
  if (pb.dirInfo.ioFlAttrib & ATTR_DIR) {
    d->dirent.d_type = DT_DIR;
    d->dirent.d_ino = (ino_t)pb.dirInfo.ioDrDirID;
  } else {
    d->dirent.d_type = DT_REG;
    d->dirent.d_ino = (ino_t)pb.hFileInfo.ioDirID;
  }
  return &d->dirent;
}

/* Starts a folder listing again from its first item. */
void rewinddir(DIR *d) {
  d->offset = 1;
  d->dirent.d_name[0] = 0;
}

void __mac_dir_set_fd(DIR *d, int fd) {
  ((struct mac_dir *)d)->fd = fd;
}

/* Ends a folder listing and releases its memory. A listing from
   fdopendir also closes its descriptor. */
int closedir(DIR *d) {
  int fd = ((struct mac_dir *)d)->fd;
  free(d);
  return fd >= 0 ? close(fd) : 0;
}

/* Puts the POSIX path of folder dir on volume vol ("/Volume/Folder/...",
   up to the volume's root, directory ID 2) in buf, or in a new block
   from malloc when buf is NULL. vol 0 and dir 0 are the current folder.
   Gives buf, or NULL with errno set. */
char *__mac_folder_path(short vol, long dir, char *buf, size_t size) {
  char path[1024];
  size_t len = 0, at = sizeof path;
  CInfoPBRec pb;
  Str255 name;
  OSErr err;
  unsigned i;
  if (!__mac_has_hfs()) {       /* the 64K ROM has no folders to name */
    errno = __mac_errno(__mac_unimpErr);
    return NULL;
  }
  path[--at] = 0;
  for (;;) {
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = vol;
    pb.dirInfo.ioFDirIndex = -1;
    pb.dirInfo.ioDrDirID = dir;
    err = PBGetCatInfoSync(&pb);
    if (err != noErr) {
      errno = __mac_errno(err);
      return NULL;
    }
    if (at < (size_t)name[0] + 1) {
      errno = ERANGE;
      return NULL;
    }
    for (i = name[0]; i > 0; i--)
      path[--at] = name[i] == '/' ? ':' : (char)name[i];
    path[--at] = '/';
    vol = pb.dirInfo.ioVRefNum;
    if (pb.dirInfo.ioDrDirID == 2 || pb.dirInfo.ioDrParID <= 1)
      break;
    dir = pb.dirInfo.ioDrParID;
  }
  len = sizeof path - 1 - at;
  if (!buf) {
    size = size > len ? size : len + 1;
    buf = malloc(size);
    if (!buf) {
      errno = ENOMEM;
      return NULL;
    }
  }
  if (size < len + 1) {
    errno = ERANGE;
    return NULL;
  }
  memcpy(buf, path + at, len + 1);
  return buf;
}

/* The POSIX path of the current folder. */
char *getcwd(char *buf, size_t size) {
  return __mac_folder_path(0, 0, buf, size);
}
