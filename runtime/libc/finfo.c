/* The Finder's information of a file (macfile.h).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <macfile.h>
#include <string.h>
#include "macos.h"
#include "mp.h"

static int info(const char *path, void *get, const void *set) {
  HParamBlockRec pb;
  Str255 name;
  short vref = 0;
  long dir = 0;
  int hfs = __mac_has_hfs();
  OSErr err;
  if ((set ? __mac_path_write(path, name, MAC_PATH_FIND) : __mac_path(path, name)) < 0)
    return -1;
  if (hfs)
    __mac_cwd(&vref, &dir);
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = name;
  pb.fileParam.ioVRefNum = vref;
  pb.fileParam.ioDirID = dir;
  err = hfs ? FMPB(PBHGetFInfoSync, &pb) : PBGetFInfoSync((ParmBlkPtr)&pb);
  if (err == noErr && get)
    memcpy(get, &pb.fileParam.ioFlFndrInfo, sizeof pb.fileParam.ioFlFndrInfo);
  if (err == noErr && set) {
    /* the call before changed the block; the dates in it stay */
    memcpy(&pb.fileParam.ioFlFndrInfo, set, sizeof pb.fileParam.ioFlFndrInfo);
    pb.fileParam.ioNamePtr = name;
    pb.fileParam.ioVRefNum = vref;
    pb.fileParam.ioDirID = dir;
    err = hfs ? FMPB(PBHSetFInfoSync, &pb) : PBSetFInfoSync((ParmBlkPtr)&pb);
  }
  if (err == noErr)
    return 0;
  errno = __mac_errno(err);
  return -1;
}

int mac_get_finder_info(const char *path, void *out) { return info(path, out, NULL); }

int mac_set_finder_info(const char *path, const void *in) { return info(path, NULL, in); }
