/* unlink and rename over the File Manager.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "macos.h"
#include "mp.h"

/* The File Manager calls here name the library's current folder (mp.h;
   0 and 0, the default folder, outside MP mode), with the H calls, which
   an MP task may make (the 64K ROM has none: the MFS calls there). */
static OSErr h_delete(StringPtr name) {
  HParamBlockRec pb;
  if (!__mac_has_hfs())
    return FSDelete(name, 0);
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = name;
  __mac_cwd(&pb.fileParam.ioVRefNum, &pb.fileParam.ioDirID);
  return FMPB(PBHDeleteSync, &pb);
}

static OSErr h_rename(StringPtr from, StringPtr to) {
  HParamBlockRec pb;
  if (!__mac_has_hfs())
    return Rename(from, 0, to);
  memset(&pb, 0, sizeof pb);
  pb.ioParam.ioNamePtr = from;
  pb.ioParam.ioMisc = (Ptr)to;
  __mac_cwd(&pb.fileParam.ioVRefNum, &pb.fileParam.ioDirID);
  return FMPB2(PBHRenameSync, &pb);
}

int unlink(const char *path) {
  Str255 name;
  OSErr err;
  if (__mac_path(path, name) < 0)
    return -1;
  __mac_cat_change_begin(); /* not inside a listing (mp.h) */
  err = h_delete(name);
  __mac_cat_change_end();
  if (err != noErr) {
    errno = __mac_errno(err);
    return -1;
  }
  return 0;
}

/* The directory ID of the folder that path[1..len] names (a Mac path
   ending in ":"), or of the current folder when len is 0. */
static OSErr folder_id(const unsigned char *path, unsigned len, long *dir) {
  CInfoPBRec pb;
  Str255 f;
  unsigned i;
  OSErr err;
  if (!__mac_has_hfs())
    return __mac_unimpErr;      /* the 64K ROM has no folders */
  memset(&pb, 0, sizeof pb);
  __mac_cwd(&pb.dirInfo.ioVRefNum, &pb.dirInfo.ioDrDirID);
  if (len) {
    for (i = 1; i <= len; i++)
      f[i] = path[i];
    f[0] = (unsigned char)len;
    pb.dirInfo.ioNamePtr = f;
    pb.dirInfo.ioFDirIndex = 0;
  } else {
    pb.dirInfo.ioNamePtr = NULL;
    pb.dirInfo.ioFDirIndex = -1;
  }
  err = FMPB(PBGetCatInfoSync, &pb);
  if (err == noErr && !(pb.dirInfo.ioFlAttrib & 0x10))
    err = dirNFErr;
  *dir = pb.dirInfo.ioDrDirID;
  return err;
}

/* The real vRefNum of the volume that path is on: the volume it names, or
   the current folder's. */
static OSErr volume_of(const unsigned char *path, short *vref) {
  HParamBlockRec pb;
  Str255 scratch;               /* PBHGetVInfo writes the volume's name here */
  long dir;
  memcpy(scratch, path, (size_t)path[0] + 1);
  memset(&pb, 0, sizeof pb);
  pb.volumeParam.ioNamePtr = scratch;
  __mac_cwd(&pb.volumeParam.ioVRefNum, &dir);
  pb.volumeParam.ioVolIndex = -1;
  {
    OSErr err = FMPB(PBHGetVInfoSync, &pb);
    if (err != noErr)
      return err;
  }
  *vref = pb.volumeParam.ioVRefNum;
  return noErr;
}

/* Whether a Mac path starts with a volume name ("Disk:a", not ":a" or "a"). */
static int names_volume(const unsigned char *path) {
  unsigned i;
  if (path[0] == 0 || path[1] == ':')
    return 0;
  for (i = 1; i <= path[0]; i++)
    if (path[i] == ':')
      return 1;
  return 0;
}

/* Moves path into the folder dir (same volume only). A path that names its
   volume is moved on that volume: with the current folder's vRefNum the
   File Manager took dir as a folder of the current folder's volume and
   failed (-127 when the current folder was on another volume; a-e2e
   rename_x, T-rnx). */
static OSErr move(unsigned char *path, long dir) {
  CMovePBRec pb;
  memset(&pb, 0, sizeof pb);
  pb.ioNamePtr = path;
  if (names_volume(path)) {
    OSErr err = volume_of(path, &pb.ioVRefNum);
    if (err != noErr)
      return err;
    pb.ioDirID = 0;
  } else {
    __mac_cwd(&pb.ioVRefNum, &pb.ioDirID);
  }
  pb.ioNewName = NULL;
  pb.ioNewDirID = dir;
  return FMPB2(PBCatMoveSync, &pb);
}

static int fail(OSErr err) {
  errno = err == badMovErr ? EXDEV : __mac_errno(err);
  return -1;
}

/* Within a folder this is the File Manager's Rename. Into another folder
   it is Rename and CatMove (HFS volumes; EXDEV across volumes). As in
   POSIX, a file already at the new path is replaced: deleted, then the
   file renamed in its place. In MP mode other threads must not see the
   moment between, and two renames onto one path must not mix their steps
   (a-files runs S3-atomic2: readers found the target missing, and renames
   failed with ENOENT): renames are made one at a time under the replace
   lock, and an open or stat that finds no file while a rename was in
   progress waits for it and looks again (mp.h, __mac_replace_overlap).
   Mac OS has no call that replaces a file in one step (PBExchangeFiles
   swaps the contents of two files that both stay). */
static int rename_locked(const char *from, const char *to);
int rename(const char *from, const char *to) {
  int r;
  __mac_cat_change_begin(); /* not inside a listing (mp.h) */
  __mac_replace_lock(1);
  r = rename_locked(from, to);
  __mac_replace_lock(0);
  __mac_cat_change_end();
  return r;
}

static int rename_locked(const char *from, const char *to) {
  Str255 a, b, mid;
  OSErr err;
  long dir;
  unsigned i, sa = 0, sb = 0, same;
  if (__mac_path(from, a) < 0 || __mac_path(to, b) < 0)
    return -1;
  for (i = 1; i <= a[0]; i++)
    if (a[i] == ':')
      sa = i;
  for (i = 1; i <= b[0]; i++)
    if (b[i] == ':')
      sb = i;
  same = sa == sb;
  for (i = 1; same && i <= sa; i++)
    same = a[i] == b[i];
  if (same) {
    err = h_rename(a, b);
    if (err == dupFNErr) {
      err = h_delete(b);
      if (err == noErr)
        err = h_rename(a, b);
    }
    return err == noErr ? 0 : fail(err);
  }
  err = folder_id(b, sb, &dir);
  if (err != noErr)
    return fail(err);
  if (sb && (names_volume(a) || names_volume(b))) {
    short va, vb;
    unsigned char folder[257];
    memcpy(folder + 1, b + 1, sb);
    folder[0] = (unsigned char)sb;
    if (volume_of(a, &va) == noErr && volume_of(folder, &vb) == noErr && va != vb) {
      errno = EXDEV;
      return -1;
    }
  }
  err = h_delete(b);
  if (err != noErr && err != fnfErr)
    return fail(err);
  /* Give the file its new name in its old folder, then move it. */
  if (sa + b[0] - sb > 255) {
    errno = ENAMETOOLONG;
    return -1;
  }
  for (i = 1; i <= sa; i++)
    mid[i] = a[i];
  for (i = sb + 1; i <= b[0]; i++)
    mid[sa + i - sb] = b[i];
  mid[0] = (unsigned char)(sa + b[0] - sb);
  same = a[0] - sa == b[0] - sb;
  for (i = 1; same && i <= a[0] - sa; i++)
    same = a[sa + i] == b[sb + i];
  if (!same) {
    err = h_rename(a, mid);
    if (err != noErr)
      return fail(err);
  }
  err = move(mid, dir);
  if (err != noErr) {
    if (!same)
      h_rename(mid, a);
    return fail(err);
  }
  return 0;
}
