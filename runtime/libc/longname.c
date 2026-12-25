/* File names of more than 31 characters.
 *
 * An HFS Plus volume keeps names of up to 255 Unicode characters. The File
 * Manager calls that take a Pascal string, which the rest of this library
 * uses, take at most 31. For an item with a longer name they give, and
 * take, an alias made from the name and the item's number
 * ("librustc_std_works#C0C.rlib"). Mac OS 9 has a second set of calls
 * (FSRef and Unicode names). Here they translate a long name to its alias
 * (path.c, for each part of a path) and an alias to its long name (dir.c),
 * make an item with a long name (open, mkdir, mkfifo) and give one to an
 * item (rename).
 *
 * The calls are weak imports, and Gestalt says whether the File Manager has
 * them. On an older system and for names of up to 31 characters nothing
 * changes. Long names must be ASCII.
 *
 * A 68k Mac has no such calls (Mac OS 9 needs a PowerPC), and its volumes are
 * HFS ones. There this file makes the alias: the first 22 characters, "#",
 * and 8 characters made from the whole name. So a path is found without
 * reading the folder. What the whole names are is in an invisible file in
 * the same folder, "~Long File Names", which readdir reads and leaves out.
 * It also tells when another name has the alias already: then the name gets
 * the next one ("#" and characters made from the name and a number).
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

/* A part of a POSIX path as a Unicode name (":" there is "/" here). */
static OSErr to_unicode(const char *c, unsigned len, UniChar *u) {
  unsigned i;
  if (len > 255)
    return bdNamErr;
  for (i = 0; i < len; i++) {
    if ((unsigned char)c[i] >= 0x80)
      return bdNamErr;
    u[i] = (UniChar)(c[i] == ':' ? '/' : c[i]);
  }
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
  OSErr err = to_unicode(c, len, u);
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

void __mac_long_name(short vref, long dir, Str255 name) {
  FSRefParam pb;
  FSRef ref;
  HFSUniStr255 u;
  unsigned i;
  if (!memchr(name + 1, '#', name[0]) || !__mac_long_names() ||
      ref_of(vref, dir, name, &ref) != noErr)
    return;
  memset(&pb, 0, sizeof pb);
  pb.ref = &ref;
  pb.outName = &u;
  if (FMPB(PBGetCatalogInfoSync, &pb) != noErr || u.length <= 31 || u.length > 255)
    return;
  for (i = 0; i < u.length; i++)
    if (u.unicode[i] >= 0x80)
      return; /* the alias, which the calls take */
  for (i = 0; i < u.length; i++)
    name[i + 1] = (unsigned char)u.unicode[i];
  name[0] = (unsigned char)u.length;
}

OSErr __mac_long_rename(StringPtr name, const char *c, unsigned len) {
  UniChar u[255];
  FSRefParam pb;
  FSRef ref, now;
  short vref;
  long dir;
  OSErr err = to_unicode(c, len, u);
  if (err != noErr)
    return err;
  __mac_cwd(&vref, &dir);
  err = ref_of(vref, dir, name, &ref);
  if (err != noErr)
    return err;
  named(&pb, &ref, u, len, &now);
  return FMPB(PBRenameUnicodeSync, &pb);
}

#else /* 68k */
#include <Files.h>
#include <stdlib.h>

#define CUT 22
static unsigned char list_name[] = "\020~Long File Names";

/* A record of the list. The last one with an alias counts. */
struct record {
  unsigned char alias[31], len;
  unsigned char name[1]; /* a "/" is a ":" of the POSIX name */
};
#define NEXT(r) ((r)->name + (r)->len)

/* The list read last. */
static struct {
  short vref;
  long dir, size;
  unsigned long date;
  unsigned char *data;
} known;

int __mac_long_names(void) { return __mac_has_hfs(); }

static unsigned char lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

#ifndef LONG_NAME_BITS
#define LONG_NAME_BITS 40 /* fewer: to test names with the same alias */
#endif

/* The alias number turn of a name. HFS sees no difference between "a" and
   "A", so the alias has none. */
static void make_alias(const char *c, unsigned len, unsigned turn, unsigned char *alias) {
  unsigned long long h = 14695981039346656037ULL;
  unsigned i;
  for (i = 0; i < len; i++) {
    unsigned char b = (unsigned char)c[i];
    h = (h ^ lower(b)) * 1099511628211ULL;
    if (i < CUT)
      alias[i] = b == ':' ? '/' : b;
  }
  h ^= h >> 40;
  h = (h & ((1ULL << LONG_NAME_BITS) - 1)) + turn;
  alias[CUT] = '#';
  for (i = CUT + 1; i < 31; i++, h >>= 5)
    alias[i] = (unsigned char)"0123456789abcdefghijkmnpqrstuvwx"[h & 31];
}

static OSErr cat_info(short vref, long dir, StringPtr name, CInfoPBRec *pb) {
  memset(pb, 0, sizeof *pb);
  pb->hFileInfo.ioNamePtr = name;
  pb->hFileInfo.ioVRefNum = vref;
  pb->hFileInfo.ioDirID = dir;
  return PBGetCatInfoSync(pb);
}

/* The list of a folder, or NULL; *size is its length. */
static unsigned char *read_list(short vref, long dir, long *size) {
  CInfoPBRec pb;
  short ref;
  *size = 0;
  if (cat_info(vref, dir, list_name, &pb) != noErr || (pb.hFileInfo.ioFlAttrib & 0x10))
    return NULL;
  if (!known.data || known.vref != vref || known.dir != dir ||
      known.size != pb.hFileInfo.ioFlLgLen || known.date != pb.hFileInfo.ioFlMdDat) {
    long n = pb.hFileInfo.ioFlLgLen;
    free(known.data);
    known.data = malloc((size_t)n + 1);
    if (!known.data || HOpenDF(vref, dir, list_name, fsRdPerm, &ref) != noErr)
      return NULL;
    if (FSRead(ref, &n, known.data) != noErr) {
      free(known.data);
      known.data = NULL;
    }
    FSClose(ref);
    known.vref = vref;
    known.dir = dir;
    known.size = n;
    known.date = pb.hFileInfo.ioFlMdDat;
  }
  if (known.data)
    *size = known.size;
  return known.data;
}

static const struct record *find_record(short vref, long dir, const unsigned char *alias) {
  long size;
  const unsigned char *p = read_list(vref, dir, &size), *end = p + size;
  const struct record *found = NULL;
  while (p && end - p > 32) {
    const struct record *r = (const struct record *)p;
    if (NEXT(r) > end)
      break; /* cut off */
    if (memcmp(r->alias + CUT, alias + CUT, 31 - CUT) == 0 && memcmp(r->alias, alias, CUT) == 0)
      found = r;
    p = NEXT(r);
  }
  return found;
}

/* Whether a record is of this name; the letter case makes no difference. */
static int is_name(const struct record *r, const char *c, unsigned len) {
  unsigned i;
  if (r->len != len)
    return 0;
  for (i = 0; i < len && lower(r->name[i]) == lower(c[i] == ':' ? '/' : (unsigned char)c[i]); i++)
    ;
  return i == len;
}

/* The alias of a name in a folder: the first that is no other name's.
   Records stay when an item goes, so a name keeps its alias. */
static OSErr find_alias(short vref, long dir, const char *c, unsigned len, Str255 alias) {
  const struct record *r;
  unsigned turn;
  alias[0] = 31;
  for (turn = 0; turn < 1000; turn++) {
    make_alias(c, len, turn, alias + 1);
    r = find_record(vref, dir, alias + 1);
    if (!r || is_name(r, c, len))
      return noErr;
  }
  return dupFNErr;
}

/* Puts a name into the list of a folder. */
static OSErr note(short vref, long dir, const char *c, unsigned len, const unsigned char *alias) {
  struct {
    struct record r;
    unsigned char more[255];
  } n;
  const struct record *old;
  FInfo info;
  short ref;
  long count = 32 + (long)len, end;
  unsigned i;
  OSErr err;
  memcpy(n.r.alias, alias, 31);
  n.r.len = (unsigned char)len;
  for (i = 0; i < len; i++)
    ((unsigned char *)&n)[32 + i] = c[i] == ':' ? '/' : (unsigned char)c[i];
  old = find_record(vref, dir, alias);
  if (old && old->len == len && memcmp(old->name, (unsigned char *)&n + 32, len) == 0)
    return noErr;
  err = HCreate(vref, dir, list_name, 'MACS', 'long');
  if (err == noErr && HGetFInfo(vref, dir, list_name, &info) == noErr) {
    info.fdFlags |= 0x4000 /* invisible */;
    HSetFInfo(vref, dir, list_name, &info);
  }
  if (err == noErr || err == dupFNErr)
    err = HOpenDF(vref, dir, list_name, fsRdWrPerm, &ref);
  if (err != noErr)
    return err;
  err = GetEOF(ref, &end);
  if (err == noErr)
    err = SetFPos(ref, fsFromStart, end);
  if (err == noErr && (err = FSWrite(ref, &count, &n)) != noErr)
    SetEOF(ref, end);
  FSClose(ref);
  return err;
}

/* The volume and the number of the folder of a Mac path ("a:b:", ":"). */
static OSErr folder_of(StringPtr folder, short *vref, long *dir) {
  CInfoPBRec pb;
  Str255 name;
  OSErr err;
  __mac_cwd(vref, dir);
  if (folder[0] == 1 && folder[1] == ':') {
    name[0] = 0;
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = *vref;
    pb.dirInfo.ioDrDirID = *dir;
    pb.dirInfo.ioFDirIndex = -1;
    err = PBGetCatInfoSync(&pb);
  } else {
    memcpy(name, folder, (size_t)folder[0] + 1);
    err = cat_info(*vref, *dir, name, &pb);
  }
  if (err == noErr && !(pb.hFileInfo.ioFlAttrib & 0x10))
    err = dirNFErr;
  *vref = pb.dirInfo.ioVRefNum;
  *dir = pb.dirInfo.ioDrDirID;
  return err;
}

OSErr __mac_long_alias(StringPtr folder, const char *c, unsigned len, int how, int *made,
                       Str255 alias) {
  CInfoPBRec pb;
  short vref;
  long dir, id;
  OSErr err;
  if (len > 255)
    return bdNamErr;
  err = folder_of(folder, &vref, &dir);
  if (err != noErr)
    return err;
  err = find_alias(vref, dir, c, len, alias);
  if (err != noErr)
    return err;
  err = cat_info(vref, dir, alias, &pb);
  if (err == noErr && !find_record(vref, dir, alias + 1))
    (void)note(vref, dir, c, len, alias + 1); /* the Finder has moved it here */
  if (err != fnfErr || (how != MAC_PATH_FILE && how != MAC_PATH_FOLDER))
    return err;
  err = note(vref, dir, c, len, alias + 1); /* first: a name without an item does no harm */
  if (err == noErr)
    err = how == MAC_PATH_FOLDER ? DirCreate(vref, dir, alias, &id)
                                 : HCreate(vref, dir, alias, 0x3F3F3F3F, 0x3F3F3F3F);
  if (err == noErr)
    *made = 1;
  return err;
}

void __mac_long_name(short vref, long dir, Str255 name) {
  const struct record *r;
  if (name[0] != 31 || name[1 + CUT] != '#')
    return;
  r = find_record(vref, dir, name + 1);
  if (r) {
    memcpy(name + 1, r->name, r->len);
    name[0] = r->len;
  }
}

OSErr __mac_long_rename(StringPtr name, const char *c, unsigned len) {
  CInfoPBRec pb;
  Str255 from, alias;
  short vref;
  long dir;
  OSErr err;
  if (len > 255)
    return bdNamErr;
  __mac_cwd(&vref, &dir);
  memcpy(from, name, (size_t)name[0] + 1);
  if (from[0] && from[from[0]] == ':')
    from[0]--;
  err = cat_info(vref, dir, from, &pb);
  if (err != noErr)
    return err;
  dir = pb.hFileInfo.ioFlParID; /* a folder has it there too */
  vref = pb.hFileInfo.ioVRefNum;
  while (from[0] && memchr(from + 1, ':', from[0])) /* the last part */
    memmove(from + 1, from + 2, --from[0]);
  err = find_alias(vref, dir, c, len, alias);
  if (err == noErr)
    err = note(vref, dir, c, len, alias + 1);
  if (err != noErr || memcmp(from, alias, 32) == 0)
    return err;
  return HRename(vref, dir, from, alias);
}

int __mac_long_list(const unsigned char *name) {
  return memcmp(name, list_name, sizeof list_name - 1) == 0;
}

int __mac_long_only(short vref, long dir, StringPtr name, int away) {
  CInfoPBRec pb, list;
  if (!__mac_has_hfs() || cat_info(vref, dir, name, &pb) != noErr ||
      !(pb.hFileInfo.ioFlAttrib & 0x10) || pb.dirInfo.ioDrNmFls != 1 ||
      cat_info(pb.dirInfo.ioVRefNum, pb.dirInfo.ioDrDirID, list_name, &list) != noErr)
    return 0;
  return !away || HDelete(pb.dirInfo.ioVRefNum, pb.dirInfo.ioDrDirID, list_name) == noErr;
}
#endif
