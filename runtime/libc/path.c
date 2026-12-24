/* POSIX paths to Mac paths.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include "macos.h"
#include "mp.h"

/* The current folder is "/", the list of volumes. The File Manager has no
   such folder, so its default folder stays where it was, and convert below
   gives a full Mac path for every relative one. */
volatile int __mac_at_root;

/* How deep the current folder is: 1 for the root of a volume. */
static int cwd_level(void) {
  CInfoPBRec pb;
  short vref;
  long dir;
  int level = 1;
  if (!__mac_has_hfs())
    return 1;                   /* the 64K ROM has no folders */
  __mac_cwd(&vref, &dir);
  for (;; level++) {
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioVRefNum = vref;
    pb.dirInfo.ioFDirIndex = -1;
    pb.dirInfo.ioDrDirID = dir;
    if (FMPB(PBGetCatInfoSync, &pb) != noErr)
      return 256;               /* not known: ".." stays the File Manager's */
    if (pb.dirInfo.ioDrDirID == 2 || pb.dirInfo.ioDrParID <= 1)
      return level;
    dir = pb.dirInfo.ioDrParID;
  }
}

/* Does the work of __mac_path. Sets *root, and gives an empty name, when
   the path is "/", which has no Mac path. */
static int convert(const char *path, Str255 out, int *root) {
  const char *p = path;
  unsigned n = 0;
  int slash = 0, colon = 0, full = path[0] == '/' || __mac_at_root;
  int level = 0;                /* folders that out goes down, less those up */
  int base = 0;                 /* cwd_level, less the folders gone up; 0: not read */

  *root = 0;
  for (; *p; p++) {
    if (*p == '/')
      slash = 1;
    if (*p == ':')
      colon = 1;
  }
  if (path[0] == '.' && path[1] == '.' && path[2] == 0)
    slash = 1;
  if (!slash && (!__mac_at_root || colon)) {
    /* A Mac path (or a plain name in the current folder). */
    for (p = path; *p; p++) {
      if (n == 255)
        goto toolong;
      out[++n] = (unsigned char)*p;
    }
    out[0] = (unsigned char)n;
    return 0;
  }
  p = path;
  while (*p == '/')
    p++;                        /* full: the first component is the volume name */
  if (!full)
    out[++n] = ':';             /* relative to the current folder */
  while (*p) {
    const char *c = p;
    unsigned len = 0;
    while (c[len] && c[len] != '/')
      len++;
    if (len == 1 && c[0] == '.') {
      /* "." adds nothing */
    } else if (len == 2 && c[0] == '.' && c[1] == '.') {
      if (!full && level == 0 && base == 0)
        base = cwd_level();
      if (full ? level <= 1 : level == 0 && base == 1) {
        full = 1;               /* up from a volume: "/", which is its own parent */
        n = 0;
        level = 0;
      } else {
        if (n == 255)
          goto toolong;
        out[++n] = ':';         /* "::" is the parent folder */
        if (full || level > 0)
          level--;
        else
          base--;
      }
    } else if (len) {
      unsigned i;
      if (n + len + 1 > 255)
        goto toolong;
      for (i = 0; i < len; i++)
        out[++n] = (unsigned char)(c[i] == ':' ? '/' : c[i]);
      out[++n] = ':';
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
  *root = full && n == 0;
  return 0;
toolong:
  errno = ENAMETOOLONG;
  return -1;
}

int __mac_path(const char *path, Str255 out) {
  int root;
  if (convert(path, out, &root) < 0)
    return -1;
  if (root) {                   /* nothing can be done to it */
    errno = EBUSY;
    return -1;
  }
  return 0;
}

int __mac_is_root(const char *path) {
  Str255 name;
  int root;
  return convert(path, name, &root) == 0 && root;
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
