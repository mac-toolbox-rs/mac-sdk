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
 * them. On an older system and for names of up to 31 characters nothing
 * changes.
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

/* A part of a POSIX path as a Unicode name of *n characters (":" there is "/"
   here), with letters and accents apart, as on the disk. */
static OSErr to_unicode(const char *s, unsigned len, UniChar *u, unsigned *n) {
  unsigned k = 0;
  while (len) {
    unsigned long c;
    unsigned used = __mac_utf8_get(s, len, &c), accent = __mac_split_mark(&c);
    if (k + (accent || c > 0xFFFF ? 2 : 1) > 255)
      return __mac_too_long_err;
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

/* ---- names that the File Manager makes no alias for ----

   An alias has at most 31 characters: the name in MacRoman, with "?" or
   something like it for what MacRoman lacks, "#", the item's number in
   hexadecimal and the extension. When the name has to be cut for that and a
   character that MacRoman lacks is in the part before the cut, Mac OS 9 leaves
   out the "#" and the number. It makes the item all the same, and gives noErr
   or, with Multiple Users on, fnfErr. No call finds the item then, by any
   name: it can't be opened or deleted. A name with an extension of one to five
   ASCII characters is spared. Measured on Mac OS 9.2.1, with numbers of 3, 5
   and 7 digits. */

/* How many characters of an alias these take, when it is more than one: from,
   to, how many. Some of a range take less. Mac OS 9.2.1 again. */
static const struct {
  unsigned short from, to, n;
} places[] = {
  {0x00D0, 0x00D0, 5}, {0x00DD, 0x00DD, 2}, {0x00DE, 0x00DE, 7}, {0x00F0, 0x00F0, 5}, {0x00FD, 0x00FD, 2},
  {0x00FE, 0x00FE, 7}, {0x0100, 0x017E, 2}, {0x01A0, 0x01A1, 2}, {0x01AF, 0x01B0, 2}, {0x01CD, 0x0217, 3},
  {0x0310, 0x0310, 2}, {0x0344, 0x0344, 2}, {0x0385, 0x0386, 2}, {0x0388, 0x038F, 2}, {0x0390, 0x0390, 3},
  {0x03AA, 0x03AF, 2}, {0x03B0, 0x03B0, 3}, {0x03CA, 0x03CE, 2}, {0x03D3, 0x03D4, 2}, {0x0401, 0x0401, 2},
  {0x0403, 0x0403, 2}, {0x0407, 0x0407, 2}, {0x040C, 0x040E, 2}, {0x0419, 0x0419, 2}, {0x0439, 0x0439, 2},
  {0x0451, 0x0451, 2}, {0x0453, 0x0453, 2}, {0x0457, 0x0457, 2}, {0x045C, 0x045E, 2}, {0x0476, 0x0477, 2},
  {0x04C1, 0x04C2, 2}, {0x04D0, 0x04D3, 2}, {0x04D6, 0x04D7, 2}, {0x04DA, 0x04DF, 2}, {0x04E2, 0x04E7, 2},
  {0x04EA, 0x04F9, 2}, {0x0929, 0x0934, 2}, {0x0958, 0x095F, 2}, {0x09B0, 0x09B0, 2}, {0x09CB, 0x09CC, 2},
  {0x09DC, 0x09DF, 2}, {0x0A59, 0x0A5E, 2}, {0x0B48, 0x0B4C, 2}, {0x0B5C, 0x0B5F, 2}, {0x0B94, 0x0B94, 2},
  {0x0BCA, 0x0BCC, 2}, {0x0C48, 0x0C48, 2}, {0x0CC0, 0x0CCB, 3}, {0x0D4A, 0x0D4C, 2}, {0x0E33, 0x0E33, 2},
  {0x0EB3, 0x0EB3, 2}, {0x0F43, 0x0F43, 2}, {0x0F4D, 0x0F5C, 2}, {0x0F69, 0x0F69, 2}, {0x0F73, 0x0F81, 3},
  {0x0F93, 0x0F93, 2}, {0x0F9D, 0x0FAC, 2}, {0x0FB9, 0x0FB9, 2}, {0x1E00, 0x1F01, 3}, {0x1F02, 0x1FAF, 4},
  {0x1FB0, 0x1FFC, 3}, {0xFB1F, 0xFB1F, 2}, {0xFB2A, 0xFB4E, 3},
};

static unsigned width(unsigned long c) {
  unsigned i, k;
  if (c > 0xFFFF)
    return 2;
  if (c >= 0xAC00 && c < 0xD7A4) /* Hangul: two or three letters */
    return (c - 0xAC00) % 28 ? 3 : 2;
  if (c >= 0x3040 && c < 0x3100) { /* kana: the voiced ones have a mark */
    k = (unsigned)(c - (c < 0x30A0 ? 0x3040 : 0x30A0));
    return (k >= 0x0C && k <= 0x22 && k % 2 == 0) || k == 0x25 || k == 0x27 || k == 0x29 ||
                   (k >= 0x30 && k <= 0x3D && k % 3 != 2) || k == 0x54 || k == 0x5E ||
                   (c >= 0x30F7 && c <= 0x30FA)
               ? 2
               : 1;
  }
  for (i = 0; i < sizeof places / sizeof *places; i++)
    if (c >= places[i].from && c <= places[i].to)
      return places[i].n;
  return 1;
}

/* Whether an item with this number and this name (in UTF-8) would have no
   alias. When in doubt, it says so. */
static int no_alias(const char *s, unsigned len, unsigned long id) {
  unsigned room = 30, least = 0, most = 0, i;
  int risk = 0;
  for (i = len; i && s[i - 1] != '.' && !(s[i - 1] & 0x80); i--)
    ;
  if (i && s[i - 1] == '.' && len - i >= 1 && len - i <= 5)
    return 0;
  do
    room--;
  while (id >>= 4);
  while (len) {
    unsigned long c;
    unsigned used = __mac_utf8_get(s, len, &c), more;
    if (__mac_roman_char(c) >= 0) {
      if (used < len) { /* a letter and its accent, when MacRoman has both in one */
        unsigned long mark;
        more = __mac_utf8_get(s + used, len - used, &mark);
        if (mark >= 0x300 && __mac_to_roman(s, used + more, NULL, 0) == 1)
          used += more;
      }
      least++;
      most++;
    } else {
      risk |= least <= room;
      least++;
      most += width(c);
    }
    s += used;
    len -= used;
  }
  return risk && most > room;
}

/* The number that the next new item of a volume gets, or a little more: another
   program may make some before. */
static unsigned long next_id(short vref) {
  HParamBlockRec pb;
  memset(&pb, 0, sizeof pb);
  pb.volumeParam.ioVRefNum = vref;
  if (FMPB(PBHGetVInfoSync, &pb) != noErr || !pb.volumeParam.ioVNxtCNID)
    return 0xFFFFFFFF;
  return (unsigned long)pb.volumeParam.ioVNxtCNID + 64;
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

static OSErr rename_ref(const FSRef *ref, const UniChar *u, unsigned len, FSRef *now) {
  FSRefParam pb;
  named(&pb, ref, u, len, now);
  return FMPB(PBRenameUnicodeSync, &pb);
}

/* The alias of an item with a long name. One without "#" and the item's number
   (no_alias) is of an item that another system made, such as Mac OS X. */
static OSErr alias_of(const FSRef *ref, FSSpec *spec) {
  FSRefParam pb;
  FSCatalogInfo info;
  unsigned i, k;
  OSErr err;
  memset(&pb, 0, sizeof pb);
  pb.ref = ref;
  pb.spec = spec;
  pb.whichInfo = kFSCatInfoNodeID;
  pb.catInfo = &info;
  err = FMPB(PBGetCatalogInfoSync, &pb);
  if (err != noErr)
    return err;
  for (i = 1; i <= spec->name[0]; i++) {
    unsigned long id = 0;
    if (spec->name[i] != '#')
      continue;
    for (k = i + 1; k <= spec->name[0]; k++) {
      unsigned d = spec->name[k];
      if (d >= '0' && d <= '9')
        id = id << 4 | (d - '0');
      else if (d >= 'A' && d <= 'F')
        id = id << 4 | (d - 'A' + 10);
      else
        break;
    }
    if (id == info.nodeID)
      return noErr;
  }
  return __mac_too_long_err;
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
  unsigned bytes = len;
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
    if (no_alias(c, bytes, next_id(__mac_volume_of(folder) ? __mac_volume_of(folder) : vref)))
      return __mac_too_long_err;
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
  err = alias_of(&ref, &spec);
  if (err == noErr)
    memcpy(alias, spec.name, (size_t)spec.name[0] + 1);
  return err;
}

/* Whether a name from a listing may be an alias without a number (no_alias): the
   File Manager still knows the item then, right after the listing. The first
   character that MacRoman lacks is a "?" in it, or not ASCII. */
static int cut(const unsigned char *name) {
  unsigned i;
  if (name[0] >= 22 && name[0] <= 30)
    for (i = 1; i <= name[0]; i++)
      if (name[i] == '?' || name[i] >= 0x80)
        return 1;
  return 0;
}

unsigned __mac_long_name(short vref, long dir, Str255 name, char out[256]) {
  struct __mac_name o = {out, 256, 0, 0x80};
  FSRefParam pb;
  FSRef ref;
  HFSUniStr255 u;
  unsigned i;
  if (!__mac_long_names() || !(memchr(name + 1, '#', name[0]) || cut(name)) ||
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
  FSCatalogInfo info;
  unsigned bytes = len;
  FSRefParam pb;
  FSRef ref, now;
  FSSpec spec;
  short vref;
  long dir;
  OSErr err = to_unicode(c, len, u, &len);
  if (err != noErr)
    return err;
  __mac_cwd(&vref, &dir);
  err = ref_of(vref, dir, name, &ref);
  if (err != noErr)
    return err;
  memset(&pb, 0, sizeof pb);
  pb.ref = &ref;
  pb.whichInfo = kFSCatInfoNodeID;
  pb.catInfo = &info;
  err = FMPB(PBGetCatalogInfoSync, &pb);
  if (err != noErr)
    return err;
  if (no_alias(c, bytes, info.nodeID))
    return __mac_too_long_err;
  err = rename_ref(&ref, u, len, &now);
  return err == noErr ? alias_of(&now, &spec) : err;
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
      alias[i] = b == ':' ? '/' : b < 0x80 ? b : '_';
  }
  for (; i < CUT; i++) /* a short name that MacRoman lacks */
    alias[i] = '_';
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
    if (!known.data)
      return NULL;
    if (HOpen(vref, dir, list_name, fsRdPerm, &ref) != noErr) {
      free(known.data); /* or it would count as the list of the folder before */
      known.data = NULL;
      return NULL;
    }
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

/* A name in UTF-8 with each accent in its letter, where MacRoman has the two in
   one, so that a name is the same however it was typed. Gives its length, or
   0 when it is too long for a record. */
static unsigned one_form(const char *c, unsigned len, char out[256]) {
  size_t n = __mac_utf8_name(c, len, out, 256);
  return n > 255 ? 0 : (unsigned)n;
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
    err = HOpen(vref, dir, list_name, fsRdWrPerm, &ref);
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
  char whole[256];
  CInfoPBRec pb;
  short vref;
  long dir, id;
  OSErr err;
  if (!(len = one_form(c, len, whole)))
    return __mac_too_long_err;
  c = whole;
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

unsigned __mac_long_name(short vref, long dir, Str255 name, char out[256]) {
  const struct record *r;
  unsigned i;
  if (name[0] != 31 || name[1 + CUT] != '#' || !(r = find_record(vref, dir, name + 1)))
    return 0;
  for (i = 0; i < r->len; i++)
    out[i] = r->name[i] == '/' ? ':' : (char)r->name[i];
  return r->len;
}

OSErr __mac_long_rename(StringPtr name, const char *c, unsigned len) {
  char whole[256];
  CInfoPBRec pb;
  Str255 from, alias;
  short vref;
  long dir;
  OSErr err;
  if (!(len = one_form(c, len, whole)))
    return __mac_too_long_err;
  c = whole;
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
