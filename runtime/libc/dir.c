/* opendir, readdir, rewinddir and closedir over the File Manager's
 * indexed GetCatInfo, and getcwd. The names are in UTF-8 (roman.c). A "/" in
 * a Mac name is ":" in the POSIX name, as runtime/libc/path.c reads it back.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "macos.h"
#include "mp.h"

#define ATTR_DIR 0x10
#define VOLUME_ROOT 2

/* The DIR fields: fd holds the volume reference number, count the folder's
   directory ID and offset the index of the next item (from 1). */

/* A listing: the DIR, and the folder descriptor that closedir closes (from
   fdopendir, else -1). */
struct mac_dir {
  DIR d;
  int fd;
};

/* Starts a listing of the folder at path. */
DIR *opendir(const char *path) {
  CInfoPBRec pb;
  Str255 name;
  struct mac_dir *m;
  DIR *d;
  int is = __mac_is_root(path);
  if (!*path) {
    errno = ENOENT;
    return NULL;
  }
  if (is) {
    pb.dirInfo.ioVRefNum = 0;
    pb.dirInfo.ioDrDirID = ROOT_ID(is);
    pb.dirInfo.ioFlAttrib = ATTR_DIR;
  } else {
    OSErr err = __mac_cat_info(path, &pb, name);
    if (err != noErr) {
      errno = __mac_errno(err);
      return NULL;
    }
  }
  if (!(pb.dirInfo.ioFlAttrib & ATTR_DIR)) {
    errno = ENOTDIR;
    return NULL;
  }
  if (__mac_user_folder(pb.dirInfo.ioVRefNum, pb.dirInfo.ioDrDirID) < 0)
    return NULL;
  m = malloc(sizeof *m);
  if (!m) {
    errno = ENOMEM;
    return NULL;
  }
  memset(m, 0, sizeof *m);
  m->fd = -1;
  d = &m->d;
  d->fd = pb.dirInfo.ioVRefNum;
  d->count = (size_t)pb.dirInfo.ioDrDirID;
  d->offset = 1;
  return d;
}

/* A listing is read whole at the first readdir (a snapshot in base): the
   File Manager lists a folder by index, so an item deleted or added while
   readdir went item by item would shift the others and one could be skipped
   or given twice, which other threads (MP tasks) do while a thread lists. A
   snapshot is used once two readings in a row agree. Records: name length, type,
   4 bytes of ID, the POSIX name. */
struct snap {
  size_t used, size, at;
  unsigned char data[1];
};

/* One reading of the folder's items, or NULL with errno. */
struct cat_call {
  union {
    CInfoPBRec pb;
    HParamBlockRec vol;
  };
  Str255 name;
  char posix[256];
};

/* The POSIX name of the item with this name in folder dir of volume vref:
   gives its length. */
static unsigned posix_name(short vref, long dir, Str255 name, char out[256]) {
  unsigned n = __mac_long_name(vref, dir, name, out);
  if (!n) {
    n = (unsigned)__mac_posix_name(name, out, 256);
    if (n > 255)                /* no such name on a Mac's own disks */
      n = 255;
  }
  return n;
}

static struct snap *read_folder_with(DIR *d, struct cat_call *c);

static struct snap *read_folder(DIR *d) {
  /* The parameter block is in the heap, 8-byte aligned, not on the stack. */
  struct cat_call *c = malloc(sizeof *c);
  struct snap *sn;
  if (!c) {
    errno = ENOMEM;
    return NULL;
  }
  sn = read_folder_with(d, c);
  free(c);
  return sn;
}

static struct snap *read_folder_with(DIR *d, struct cat_call *c) {
  struct snap *sn = malloc(sizeof *sn + 1024);
  short index, extra = 0, more = -1;
  long dir = (long)d->count;
  const struct __mac_root *r = __mac_root();
  if (!sn) {
    errno = ENOMEM;
    return NULL;
  }
  sn->used = sn->at = 0;
  sn->size = 1024;
  for (index = 1;; index++) {
    CInfoPBRec *pbp = &c->pb;
    unsigned char *name = c->name;
    OSErr err;
    unsigned long id;
    unsigned len;
#define pb (*pbp)
    if (r && dir == ALL_VOLUMES && extra >= 0) {
      /* "/" has "Volumes" and the folders of the Unix root. */
      char full[8] = "/";
      const char *s = extra ? __mac_root_nth((unsigned)extra - 1) : "Volumes";
      extra++;
      index = 0;                /* the volumes follow, from 1 */
      if (!s) {
        extra = -1;
        continue;
      }
      if (extra == 1) {
        pb.dirInfo.ioFlAttrib = ATTR_DIR;
        pb.dirInfo.ioDrDirID = VOLUMES_FOLDER;
      } else {
        strcpy(full + 1, s);
        if (__mac_cat_info(full, &pb, name) != noErr)
          continue;
      }
      name[0] = (unsigned char)strlen(s);
      memcpy(name + 1, s, name[0]);
      err = noErr;
      goto read;
    }
    if (ID_ROOT(dir)) {
      memset(&c->vol, 0, sizeof c->vol);
      c->vol.volumeParam.ioNamePtr = name;
      c->vol.volumeParam.ioVolIndex = index;
      err = FMPB(PBHGetVInfoSync, &c->vol);
      if (err == nsvErr)
        break;
      if (r && dir == ALL_VOLUMES) {
        char c[8];              /* a volume "usr" is only in "/Volumes" */
        memcpy(c, name + 1, name[0] < 8 ? name[0] : 0);
        if (name[0] < 8 && (__mac_root_name(c, name[0], NULL) || memcmp(name, "\007Volumes", 8) == 0))
          continue;
      }
      /* as the root folder of the volume */
      pb.dirInfo.ioFlAttrib = ATTR_DIR;
      pb.dirInfo.ioDrDirID = VOLUME_ROOT;
      goto read;
    }
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = (short)d->fd;
    pb.dirInfo.ioFDirIndex = index;
    pb.dirInfo.ioDrDirID = (long)d->count;
    err = FMPB(PBGetCatInfoSync, &pb);
    if (err == fnfErr) {
      /* "/home" has the homes of the users of Multiple Users too, of those
         who have used one. */
      const char *user;
      if (more < 0 && (!r || __mac_cat_info("/home", &pb, name) != noErr ||
                       pb.dirInfo.ioVRefNum != (short)d->fd || pb.dirInfo.ioDrDirID != dir))
        break;
      while ((user = __mac_home_nth(++more)) != NULL) {
        char full[40] = "/home/";
        if (__mac_cat_info(strcat(full, user), &pb, name) == noErr)
          break;
      }
      if (!user)
        break;
      name[0] = (unsigned char)strlen(user);
      memcpy(name + 1, user, name[0]);
      err = noErr;
    }
  read:
    if (err != noErr) {
      free(sn);
      errno = __mac_errno(err);
      return NULL;
    }
    /* Not "\0\0\0\0HFS+ Private Data", a folder of Mac OS X in the root of a
       disk: no path can name it, and as an empty name it is the root again,
       in which whoever walks through the folders never comes to an end. */
    if (name[0] == 0 || memchr(name + 1, 0, name[0]))
      continue;
    if (__mac_long_list(name))
      continue;
    len = posix_name((short)d->fd, (long)d->count, name, c->posix);
    if (sn->used + 6 + len > sn->size) {
      struct snap *bigger = realloc(sn, sizeof *sn + sn->size * 2);
      if (!bigger) {
        free(sn);
        errno = ENOMEM;
        return NULL;
      }
      sn = bigger;
      sn->size *= 2;
    }
    id = (pb.dirInfo.ioFlAttrib & ATTR_DIR) ? (unsigned long)pb.dirInfo.ioDrDirID
                                            : (unsigned long)pb.hFileInfo.ioDirID;
    sn->data[sn->used] = (unsigned char)len;
    sn->data[sn->used + 1] = (pb.dirInfo.ioFlAttrib & ATTR_DIR) ? DT_DIR : IS_LINK(pb.hFileInfo.ioFlFndrInfo) ? DT_LNK : DT_REG;
    memcpy(&sn->data[sn->used + 2], &id, 4);
    memcpy(&sn->data[sn->used + 6], c->posix, len);
    sn->used += 6 + len;
#undef pb
  }
  return sn;
}

static int same(const struct snap *a, const struct snap *b) {
  size_t i;
  if (a->used != b->used)
    return 0;
  for (i = 0; i < a->used; i++)
    if (a->data[i] != b->data[i])
      return 0;
  return 1;
}

/* The snapshot: readings until two in a row agree (at most 6), so that a
   reading made while the folder changed is not used. In MP mode the other
   threads' changes of the folder tree wait while it is read (mp.h,
   __mac_cat_list_begin): two readings can agree on a wrong list when a
   change falls between the calls of each. */
static struct snap *take_snap_locked(DIR *d);
static struct snap *take_snap(DIR *d) {
  struct snap *sn;
  int saved;
  __mac_cat_list_begin();
  sn = take_snap_locked(d);
  saved = errno;
  __mac_cat_list_end();
  errno = saved;
  return sn;
}

static struct snap *take_snap_locked(DIR *d) {
  struct snap *a = read_folder(d), *b;
  int tries;
  for (tries = 0; a && tries < 5; tries++) {
    b = read_folder(d);
    if (!b)
      break;
    if (same(a, b)) {
      free(b);
      break;
    }
    free(a);
    a = b;
  }
  return a;
}

/* Gives the next item of a folder, or NULL at the end. */
struct dirent *readdir(DIR *d) {
  struct snap *sn = (struct snap *)d->base;
  unsigned len;
  unsigned long id;
  if (!sn) {
    sn = take_snap(d);
    if (!sn)
      return NULL;
    d->base = (long)sn;
  }
  if (sn->at >= sn->used)
    return NULL;                /* the end: errno is not changed */
  len = sn->data[sn->at];
  memcpy(d->dirent.d_name, &sn->data[sn->at + 6], len);
  d->dirent.d_name[len] = 0;
  d->dirent.d_type = sn->data[sn->at + 1];
  memcpy(&id, &sn->data[sn->at + 2], 4);
  d->dirent.d_ino = (ino_t)id;
  sn->at += 6 + len;
  d->offset++;
  return &d->dirent;
}

/* Starts a folder listing again from its first item (a new snapshot). */
void rewinddir(DIR *d) {
  free((void *)d->base);
  d->base = 0;
  d->offset = 1;
}

void __mac_dir_set_fd(DIR *d, int fd) {
  ((struct mac_dir *)d)->fd = fd;
}

/* Ends a folder listing and releases its memory. A listing from
   fdopendir also closes its descriptor. */
int closedir(DIR *d) {
  int fd = ((struct mac_dir *)d)->fd;
  free((void *)d->base);
  free(d);
  return fd >= 0 ? close(fd) : 0;
}

/* Puts the POSIX path of folder dir on volume vol ("/Volume/Folder/...",
   up to the volume's root, directory ID 2) in buf, or in a new block
   from malloc when buf is NULL. vol 0 and dir 0 are the current folder.
   Gives buf, or NULL with errno set. */
char *__mac_folder_path(short vol, long dir, char *buf, size_t size) {
  char path[1024], posix[256];
  size_t len = 0, at = sizeof path;
  CInfoPBRec pb;
  Str255 name;
  OSErr err;
  const struct __mac_root *r = __mac_root();
  if (!__mac_has_hfs()) {       /* the 64K ROM has no folders to name */
    errno = __mac_errno(__mac_unimpErr);
    return NULL;
  }
  path[--at] = 0;
  if (r && !ID_ROOT(dir) && (!vol || !dir)) {    /* the current folder's real numbers */
    WDPBRec wd;
    memset(&wd, 0, sizeof wd);
    if (PBHGetVolSync(&wd) == noErr) {
      vol = wd.ioWDVRefNum;
      dir = wd.ioWDDirID;
    }
  }
  if (dir == ALL_VOLUMES)
    path[--at] = '/';
  if (dir == VOLUMES_FOLDER)
    memcpy(path + (at -= 8), "/Volumes", 8);
  while (!ID_ROOT(dir)) {
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = vol;
    pb.dirInfo.ioFDirIndex = -1;
    pb.dirInfo.ioDrDirID = dir;
    err = FMPB(PBGetCatInfoSync, &pb);
    if (err != noErr) {
      errno = __mac_errno(err);
      return NULL;
    }
    if (pb.dirInfo.ioDrDirID != 2)
      len = posix_name(pb.dirInfo.ioVRefNum, pb.dirInfo.ioDrParID, name, posix);
    else                        /* a volume */
      len = __mac_posix_name(name, posix, sizeof posix);
    if (at < len + 1) {
      errno = ENAMETOOLONG; /* no larger buf helps */
      return NULL;
    }
    memcpy(path + (at -= len), posix, len);
    path[--at] = '/';
    vol = pb.dirInfo.ioVRefNum;
    if (r) {
      /* The short names of the Unix root's folders, and "/home/USER". */
      int fixed = __mac_root_name(path + at + 1, (unsigned)len, NULL);
      if (fixed && vol == r->vref && pb.dirInfo.ioDrParID == r->dir)
        break;
      if ((fixed || memcmp(name, "\007Volumes", 8) == 0) && pb.dirInfo.ioDrDirID == 2 && at >= 8)
        memcpy(path + (at -= 8), "/Volumes", 8);
      const char *user = __mac_home_name(vol, pb.dirInfo.ioDrParID, name);
      if (user) {
        size_t n = strlen(user);
        at += 5;                /* "/Unix" */
        if (at < n + 6) {
          errno = ENAMETOOLONG; /* no larger buf helps */
          return NULL;
        }
        memcpy(path + (at -= n), user, n);
        memcpy(path + (at -= 6), "/home/", 6);
        break;
      }
    }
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

int __mac_item_path(short vol, long dir, const unsigned char *name, char *buf) {
  char posix[256];
  size_t len, n;
  if (!__mac_folder_path(vol, dir, buf, PATH_MAX))
    return -1;
  len = posix_name(vol, dir, (unsigned char *)name, posix);
  n = strlen(buf);
  if (n + 1 + len >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return -1;
  }
  if (n > 1)
    buf[n++] = '/';
  memcpy(buf + n, posix, len);
  buf[n + len] = 0;
  return 0;
}

/* The POSIX path of the current folder. */
char *getcwd(char *buf, size_t size) {
  short vref;
  long dir;
  __mac_cwd(&vref, &dir);
  if (__mac_at_root)
    dir = ROOT_ID(__mac_at_root);
  return __mac_folder_path(vref, dir, buf, size);
}
