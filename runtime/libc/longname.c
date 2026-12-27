/* File names of more than 31 characters, or with characters that MacRoman
 * lacks.
 *
 * An HFS Plus volume keeps names of up to 255 Unicode characters. The File
 * Manager calls that take a Pascal string, which the rest of this library
 * uses, take at most 31. For an item with a longer name they give, and
 * take, an alias made from the name and the item's number
 * ("librustc_std_works#C0C.rlib"), and so for a name that MacRoman cannot
 * write. Below, a long name is one of either kind. Mac OS 9 has a second set of calls
 * (FSRef and Unicode names). Here they translate a long name to its alias
 * (path.c, for each part of a path) and an alias to its long name (dir.c),
 * make an item with a long name (open, mkdir, mkfifo) and give one to an
 * item (rename).
 *
 * The calls are weak imports, and Gestalt says whether the File Manager has
 * them. On an older system, on a 68k Mac (Mac OS 9 needs a PowerPC) and for
 * names of up to 31 characters nothing changes.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <string.h>
#include "macos.h"
#include "mp.h"

#if defined(__powerpc__)
#include <Files.h>
#include <Gestalt.h>

#pragma weak PBMakeFSRefSync
#pragma weak PBMakeFSRefUnicodeSync
#pragma weak PBCreateFileUnicodeSync
#pragma weak PBCreateDirectoryUnicodeSync
#pragma weak PBGetCatalogInfoSync
#pragma weak PBRenameUnicodeSync

#define HAS_HFS_PLUS_APIS (1L << 12) /* gestaltFSAttr, bit gestaltHasHFSPlusAPIs */

/* The first call is on the main thread, before there are tasks (mp.c). */
int __mac_long_names(void) {
  static volatile signed char known;
  if (!known) {
    long v = 0;
    known = Gestalt('fs  ', &v) == noErr && (v & HAS_HFS_PLUS_APIS) && PBMakeFSRefSync &&
                    PBMakeFSRefUnicodeSync && PBCreateFileUnicodeSync &&
                    PBCreateDirectoryUnicodeSync && PBGetCatalogInfoSync && PBRenameUnicodeSync
                ? 1
                : -1;
  }
  return known > 0;
}

/* A part of a POSIX path as a Unicode name of *n characters (":" there is "/"
   here), with letters and accents apart, as on the disk. */
static OSErr to_unicode(const char *s, unsigned len, UniChar *u, unsigned *n) {
  unsigned k = 0;
  while (len) {
    unsigned long c;
    unsigned used = __mac_utf8_get(s, len, &c), accent = __mac_split_mark(&c);
    if (k + (accent || c > 0xFFFF ? 2 : 1) > 255)
      return bdNamErr;
    if (c > 0xFFFF) {
      u[k++] = (UniChar)(0xD7C0 + (c >> 10));
      u[k++] = (UniChar)(0xDC00 | (c & 0x3FF));
    } else {
      u[k++] = (UniChar)(c == ':' ? '/' : c);
      if (accent)
        u[k++] = (UniChar)accent;
    }
    s += used;
    len -= used;
  }
  *n = k;
  return noErr;
}

/* The item that a Mac path names, from folder dir of volume vref. */
static OSErr ref_of(short vref, long dir, StringPtr name, FSRef *ref) {
  FSRefParam pb;
  memset(&pb, 0, sizeof pb);
  pb.ioNamePtr = name;
  pb.ioVRefNum = vref;
  pb.ioDirID = dir;
  pb.newRef = ref;
  return FMPB(PBMakeFSRefSync, &pb);
}

static void named(FSRefParam *pb, const FSRef *ref, const UniChar *u, unsigned len, FSRef *out) {
  memset(pb, 0, sizeof *pb);
  pb->ref = ref;
  pb->name = u;
  pb->nameLength = len;
  pb->newRef = out;
}

OSErr __mac_long_alias(StringPtr folder, const char *c, unsigned len, int how, int *made,
                       Str255 alias) {
  UniChar u[255];
  FSRefParam pb;
  FSRef parent, ref;
  FSSpec spec;
  short vref;
  long dir;
  unsigned long g;
  OSErr err = to_unicode(c, len, u, &len);
  if (err != noErr)
    return err;
  __mac_cwd(&vref, &dir);
  err = ref_of(vref, dir, folder, &parent);
  if (err != noErr)
    return err;
  g = __mac_replace_gen();
  named(&pb, &parent, u, len, &ref);
  err = FMPB(PBMakeFSRefUnicodeSync, &pb);
  if (err == fnfErr && how != MAC_PATH_RENAME && __mac_replace_overlap(g)) {
    /* a rename replaced the item meanwhile (mp.h) */
    named(&pb, &parent, u, len, &ref);
    err = FMPB(PBMakeFSRefUnicodeSync, &pb);
    __mac_replace_lock(0);
  }
  if (err == fnfErr && (how == MAC_PATH_FILE || how == MAC_PATH_FOLDER)) {
    named(&pb, &parent, u, len, &ref);
    __mac_create_begin(); /* not inside a listing or a rename (mp.h) */
    err = how == MAC_PATH_FOLDER ? FMPB(PBCreateDirectoryUnicodeSync, &pb)
                                 : FMPB(PBCreateFileUnicodeSync, &pb);
    __mac_create_end();
    if (err == noErr) {
      *made = 1;
    } else if (err == dupFNErr) { /* another thread has just made it */
      named(&pb, &parent, u, len, &ref);
      err = FMPB(PBMakeFSRefUnicodeSync, &pb);
    }
  }
  if (err != noErr)
    return err;
  memset(&pb, 0, sizeof pb);
  pb.ref = &ref;
  pb.spec = &spec;
  err = FMPB(PBGetCatalogInfoSync, &pb);
  if (err == noErr)
    memcpy(alias, spec.name, (size_t)spec.name[0] + 1);
  return err;
}

unsigned __mac_long_name(short vref, long dir, Str255 name, char out[256]) {
  struct __mac_name o = {out, 256, 0, 0x80};
  FSRefParam pb;
  FSRef ref;
  HFSUniStr255 u;
  unsigned i;
  if (!memchr(name + 1, '#', name[0]) || !__mac_long_names() ||
      ref_of(vref, dir, name, &ref) != noErr)
    return 0;
  memset(&pb, 0, sizeof pb);
  pb.ref = &ref;
  pb.outName = &u;
  if (FMPB(PBGetCatalogInfoSync, &pb) != noErr || u.length > 255)
    return 0;
  for (i = 0; i < u.length; i++) {
    unsigned long c = u.unicode[i];
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < u.length && (u.unicode[i + 1] & 0xFC00) == 0xDC00)
      c = ((c - 0xD7C0) << 10) + (u.unicode[++i] & 0x3FF);
    if (!c || (c >= 0xD800 && c < 0xE000))
      return 0; /* not to be written in UTF-8: the alias, which the calls take */
    __mac_name_add(&o, c == '/' ? ':' : c);
  }
  i = (unsigned)__mac_name_end(&o);
  /* more bytes than a dirent has: the alias. A "#" of a short name: itself. */
  return i < 256 && __mac_is_long(out, i) ? i : 0;
}

OSErr __mac_long_rename(StringPtr name, const char *c, unsigned len) {
  UniChar u[255];
  FSRefParam pb;
  FSRef ref, now;
  short vref;
  long dir;
  OSErr err = to_unicode(c, len, u, &len);
  if (err != noErr)
    return err;
  __mac_cwd(&vref, &dir);
  err = ref_of(vref, dir, name, &ref);
  if (err != noErr)
    return err;
  named(&pb, &ref, u, len, &now);
  return FMPB(PBRenameUnicodeSync, &pb);
}
#endif
