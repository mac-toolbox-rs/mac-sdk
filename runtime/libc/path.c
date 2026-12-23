/* POSIX paths to Mac paths.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include "macos.h"

int __mac_path(const char *path, Str255 out) {
  return __mac_path_for(path, out, MAC_PATH_FIND);
}

int __mac_path_for(const char *path, Str255 out, int how) {
  const char *p = path;
  unsigned n = 0;
  int slash = 0, made = 0;

  for (; *p; p++)
    if (*p == '/')
      slash = 1;
  /* A long name alone is not a Mac path: no Mac path has such a part. */
  if (!slash && !(p - path > 31 && !strchr(path, ':') && __mac_long_names())) {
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
  if (*p == '/') {
    /* Absolute: the first component is the volume name. */
    while (*p == '/')
      p++;
  } else {
    out[++n] = ':';             /* relative to the current folder */
  }
  while (*p) {
    const char *c = p;
    unsigned len = 0;
    while (c[len] && c[len] != '/')
      len++;
    if (len == 1 && c[0] == '.') {
      /* "." adds nothing */
    } else if (len == 2 && c[0] == '.' && c[1] == '.') {
      if (n == 255)
        goto toolong;
      out[++n] = ':';           /* "::" is the parent folder */
    } else if (len > 31 && n && __mac_long_names()) {
      /* The File Manager's alias for a long name (longname.c). */
      Str255 alias;
      const char *e = c + len;
      OSErr err;
      while (*e == '/')
        e++;
      out[0] = (unsigned char)n;
      err = __mac_long_alias(out, c, len, *e && how != MAC_PATH_RENAME ? MAC_PATH_FIND : how, &made,
                             alias);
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
    } else if (len) {
      unsigned i;
      if (n + len + 1 > 255)
        goto toolong;
      for (i = 0; i < len; i++)
        out[++n] = (unsigned char)(c[i] == ':' ? '/' : c[i]);
      out[++n] = ':';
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
    if (colons || path[0] != '/')
      n--;
  }
  out[0] = (unsigned char)n;
  return made;
toolong:
  errno = ENAMETOOLONG;
  return -1;
}

#if defined(__powerpc__)
#include "mp.h"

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
    if (PBHGetVolSync(&pb) == noErr && (pb.ioWDVRefNum != cwd_vref || pb.ioWDDirID != cwd_dir))
      __mac_cwd_set(pb.ioWDVRefNum, pb.ioWDDirID);
  }
  do {
    q = __atomic_load_n(&cwd_seq, __ATOMIC_ACQUIRE);
    *vref = cwd_vref;
    *dir = cwd_dir;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
  } while ((q & 1) || __atomic_load_n(&cwd_seq, __ATOMIC_RELAXED) != q);
}
#endif
