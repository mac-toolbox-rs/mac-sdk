/* POSIX paths to Mac paths.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <limits.h>
#include <macfile.h>
#include <stdint.h>
#include <string.h>
#include "macos.h"
#include "mp.h"

/* The current folder is "/" or "/Volumes" (macos.h). The File Manager has no
   such folders, so its default folder stays where it was, and convert below
   gives a full Mac path for every relative one. */
volatile int __mac_at_root;

/* Puts the real numbers in *vref and *dir when they stand for the default
   folder (0). */
static void real_folder(short *vref, long *dir) {
  WDPBRec pb;
  if (*vref && *dir)
    return;
  memset(&pb, 0, sizeof pb);
  if (PBHGetVolSync(&pb) == noErr) {
    *vref = pb.ioWDVRefNum;
    *dir = pb.ioWDDirID;
  }
}

/* How deep the current folder is: 1 for what is in "/", the root of a volume
   or a folder of the Unix root. *user is 1 when it is in "/home/USER". */
static int cwd_level(int *user) {
  const struct __mac_root *r = __mac_root();
  Str255 name;
  char c[8];
  CInfoPBRec pb;
  short vref;
  long dir;
  int level = 1;
  if (!__mac_has_hfs())
    return 1;                   /* the 64K ROM has no folders */
  __mac_cwd(&vref, &dir);
  if (r)
    real_folder(&vref, &dir);
  for (;; level++) {
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = vref;
    pb.dirInfo.ioFDirIndex = -1;
    pb.dirInfo.ioDrDirID = dir;
    if (FMPB(PBGetCatInfoSync, &pb) != noErr)
      return 256;               /* not known: ".." stays the File Manager's */
    if (pb.dirInfo.ioDrDirID == 2 || pb.dirInfo.ioDrParID <= 1)
      return level;
    if (r && vref == r->vref && pb.dirInfo.ioDrParID == r->dir && name[0] < sizeof c) {
      memcpy(c, name + 1, name[0]);
      if (__mac_root_name(c, name[0], NULL))
        return level;
    }
    if (r && __mac_home_name(vref, pb.dirInfo.ioDrParID, name)) {
      *user = 1;
      return level + 1;
    }
    dir = pb.dirInfo.ioDrParID;
  }
}

/* Does the work of __mac_path_for; a how of -1 looks nothing up. Sets *root to
   what __mac_is_root gives; the name is then empty. */
static int convert(const char *path, Str255 out, int how, int *root) {
  const char *p = path;
  unsigned n = 0;
  int slash = 0, made = 0, colon = 0, full = path[0] == '/' || __mac_at_root;
  int level = 0;                /* folders that out goes down, less those up */
  int base = 0;                 /* cwd_level, less the folders gone up; 0: not read */
  /* For a full path: the folder of macos.h that the path is in now, 0 in a
     volume; and the one that the volume is in. */
  int at = path[0] == '/' || !__mac_at_root ? IS_ROOT : __mac_at_root, from = at;
  int home = 0, user = 0;       /* out is "/home"; out is "/home/USER" */
  const struct __mac_root *r;
  int m;                        /* the characters of a name in MacRoman */

  *root = 0;
  for (; *p; p++) {
    if (*p == '/')
      slash = 1;
    if (*p == ':')
      colon = 1;
  }
  if (path[0] && path[0] != '/' && !colon && !__mac_at_root && p - path < 1000 && __mac_in_home()) {
    /* In "/home" the homes of other users are elsewhere on the disk. */
    char whole[1024] = "/home/";
    strcat(whole, path);
    return convert(whole, out, how, root);
  }
  if (path[0] == '.' && path[1] == '.' && path[2] == 0)
    slash = 1;
  if (!slash && (!__mac_at_root || colon)) {
    /* A Mac path (or a plain name in the current folder). A long name alone is
       not one: no Mac path has such a part. */
    m = __mac_to_roman(path, (size_t)(p - path), out + 1, 255);
    if (colon || how < 0 || (m >= 0 && m <= 31) || !__mac_long_names()) {
      if (m > 255)
        goto toolong;
      if (m < 0 && how >= 0) {
        p = "";
        goto noname;
      }
      out[0] = (unsigned char)(m < 0 ? 0 : m);
      return 0;
    }
  }
  p = path;
  while (*p == '/')
    p++;                        /* full: the first component is the volume name */
  if (!full)
    out[++n] = ':';             /* relative to the current folder */
  r = __mac_root();
  while (*p) {
    const char *c = p, *mac;
    unsigned len = 0;
    while (c[len] && c[len] != '/')
      len++;
    m = __mac_to_roman(c, len, out + n + 1, 255 - n); /* used below, or written over */
    if (m < 0 && how < 0)
      m = 0;                    /* the name does not matter then */
    if (len == 1 && c[0] == '.') {
      /* "." adds nothing */
    } else if (len == 2 && c[0] == '.' && c[1] == '.') {
      if (!full && level == 0 && base == 0)
        base = cwd_level(&user);
      if (full ? level <= 1 : level == 0 && base == 1) {
        /* Up from a volume: "/", which is its own parent. */
        at = full && !at ? from : IS_ROOT;
        full = 1;
        n = 0;
        level = 0;
      } else if (user && (full ? level : level + base) == 2) {
        if (!full) {            /* the current folder is "/home/USER" */
          full = 1;
          at = 0;
          from = IS_ROOT;
        }
        memcpy(out + 1, r->path + 1, n = r->path[0]); /* up to "/home" */
        memcpy(out + n + 1, "home:", 5);
        n += 5;
        level = 1;
        home = 1;
        user = 0;
      } else {
        if (n == 255)
          goto toolong;
        out[++n] = ':';         /* "::" is the parent folder */
        if (full || level > 0)
          level--;
        else
          base--;
        home = 0;
      }
    } else if ((m < 0 || m > 31) && n && how >= 0 && __mac_long_names()) {
      /* The File Manager's alias for a long name (longname.c). */
      Str255 alias;
      const char *e = c + len;
      OSErr err;
      while (*e == '/')
        e++;
      out[0] = (unsigned char)n;
      err = __mac_long_alias(out, c, len, *e && how != MAC_PATH_RENAME ? MAC_PATH_FIND : how, &made,
                             alias);
      if (err == bdNamErr && m < 0) { /* on a volume that has no Unicode names */
        p = e;
        goto noname;
      }
      if (err == bdNamErr)
        goto toolong;
      if (err != noErr) {
        errno = __mac_errno(err);
        return -1;
      }
      if (n + alias[0] + 1 > 255)
        goto toolong;
      memcpy(out + n + 1, alias + 1, alias[0]);
      n += alias[0];
      out[++n] = ':';
      home = 0;
      level++;
    } else if (len && r && full && at == IS_ROOT && len == 7 && memcmp(c, "Volumes", 7) == 0) {
      at = IS_VOLUMES;
    } else if (len && r && full && at == IS_ROOT && __mac_root_name(c, len, &mac)) {
      const unsigned char *tmp = c[0] == 't' ? __mac_root_tmp() : NULL;
      if (tmp) {
        memcpy(out + 1, tmp + 1, n = tmp[0]);
      } else {
        memcpy(out + 1, r->path + 1, n = r->path[0]);
        if (n + strlen(mac) > 255)
          goto toolong;
        memcpy(out + n + 1, mac, strlen(mac));
        n += strlen(mac);
      }
      home = len == 4;          /* only "home" has 4 letters */
      from = at;
      at = 0;
      level = 1;
    } else if (home && level == 1 && len && (len != strlen(r->owner) || memcmp(c, r->owner, len) != 0) &&
               __mac_home_path(c, len, out)) {
      n = out[0];
      home = 0;
      user = 1;
      level = 2;
    } else if (len) {
      if (m < 0) {
        for (p = c + len; *p == '/'; p++)
          ;
        goto noname;
      }
      if (n + (unsigned)m + 1 > 255)
        goto toolong;
      for (; m; m--)
        if (out[++n] == ':')
          out[n] = '/';
      out[++n] = ':';
      if (full && at) {
        from = at;
        at = 0;
      }
      home = 0;
      level++;
    }
    p = c + len;
    while (*p == '/')
      p++;
  }
  /* Drop the last ":" after a file name, but keep it after a lone volume
     name ("/Disk" is "Disk:"). */
  if (n > 1 && out[n] == ':' && out[n - 1] != ':') {
    unsigned i, colons = 0;
    for (i = 1; i < n; i++)
      if (out[i] == ':')
        colons++;
    if (colons || !full)
      n--;
  }
  out[0] = (unsigned char)n;
  *root = full && n == 0 ? at : 0;
  return made;
toolong:
  errno = ENAMETOOLONG;
  return -1;
noname:
  /* No item here can have a name with such a character. p is what follows it. */
  errno = *p || how == MAC_PATH_FIND ? ENOENT : EILSEQ;
  return -1;
}

int __mac_path(const char *path, Str255 out) {
  return __mac_path_for(path, out, MAC_PATH_FIND);
}

/* Whether a program of a session (users.c) may make an item at path: 1, or 0
   with errno set. Asked before convert, which makes one with a long name. */
static int may_make(const char *path) {
  char up[1024];
  Str255 name;
  size_t n = strlen(path);
  int root;
  while (n && path[n - 1] == '/')
    n--;
  while (n && path[n - 1] != '/')
    n--;
  if (n > sizeof up - 3)
    return errno = ENAMETOOLONG, 0;
  memcpy(up, path, n);          /* the folder's path, and a short name in it */
  memcpy(up + n, "x", 2);
  return convert(up, name, MAC_PATH_RENAME, &root) >= 0 && (root || __mac_user_item(name, 1) == 0);
}

static int path_for(const char *path, Str255 out, int how, int write) {
  int root, made;
  char linked[PATH_MAX];
  if (!(how & MAC_PATH_PLAIN)) {
    int last = how != MAC_PATH_FOLDER && how != MAC_PATH_RENAME && !(how & MAC_PATH_LINK);
    if (!(path = __mac_follow(path, linked, last)))
      return -1;
  }
  how &= 0xFF;
  if (__mac_session[0] && (how == MAC_PATH_FILE || how == MAC_PATH_FOLDER) && !may_make(path)) {
    if (write || errno != EACCES)
      return -1;
    how = MAC_PATH_FIND;
  }
  made = convert(path, out, how, &root);
  if (made < 0)
    return -1;
  if (root) {                   /* nothing can be done to it */
    errno = EBUSY;
    return -1;
  }
  if (!made && __mac_user_item(out, write) < 0)
    return -1;
  return made;
}

int __mac_path_for(const char *path, Str255 out, int how) { return path_for(path, out, how, 0); }

int __mac_path_write(const char *path, Str255 out, int how) { return path_for(path, out, how, 1); }

/* macfile.h */
int mac_pascal_path(const char *path, unsigned char name[256]) { return __mac_path(path, name); }

int __mac_is_root(const char *path) {
  Str255 name;
  int root;
  return convert(path, name, -1, &root) == 0 ? root : 0;
}

#if defined(__powerpc__)

/* The library's current folder in MP mode (mp.h). The two words are kept
   with a sequence number, so a task never reads one folder's volume with
   another's directory ID. */
static volatile uint32_t cwd_seq;
static volatile short cwd_vref;
static volatile long cwd_dir;

void __mac_cwd_set(short vref, long dir) {
  uint32_t q = __atomic_load_n(&cwd_seq, __ATOMIC_RELAXED);
  __atomic_store_n(&cwd_seq, q + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  cwd_vref = vref;
  cwd_dir = dir;
  __atomic_store_n(&cwd_seq, q + 2, __ATOMIC_RELEASE);
}

void __mac_cwd(short *vref, long *dir) {
  uint32_t q;
  if (!__mac_mp) {
    *vref = 0;
    *dir = 0;
    return;
  }
  if (!__mac_mp_on_task()) {
    /* The main thread's default folder, which the program may have changed
       (HSetVol, Standard File): read it again, and keep it for the tasks. */
    WDPBRec pb;
    memset(&pb, 0, sizeof pb);
    if (PBHGetVolSync(&pb) == noErr && (pb.ioWDVRefNum != cwd_vref || pb.ioWDDirID != cwd_dir)) {
      __mac_cwd_set(pb.ioWDVRefNum, pb.ioWDDirID);
      __mac_at_root = 0;
    }
  }
  do {
    q = __atomic_load_n(&cwd_seq, __ATOMIC_ACQUIRE);
    *vref = cwd_vref;
    *dir = cwd_dir;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
  } while ((q & 1) || __atomic_load_n(&cwd_seq, __ATOMIC_RELAXED) != q);
}

#endif

/* The current folder itself, also outside MP mode; on the main thread. */
void __mac_folder_now(short *vref, long *dir) {
  WDPBRec pb;
  __mac_cwd(vref, dir);
  memset(&pb, 0, sizeof pb);
  if (!__mac_mp && PBHGetVolSync(&pb) == noErr) {
    *vref = pb.ioWDVRefNum;
    *dir = pb.ioWDDirID;
  }
}
