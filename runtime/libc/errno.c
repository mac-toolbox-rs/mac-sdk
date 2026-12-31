/* File Manager and Memory Manager results as errno values.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include "macos.h"

int __mac_errno(OSErr err) {
  switch (err) {
  case fnfErr: case nsvErr: case dirNFErr: return ENOENT;
  case dupFNErr: return EEXIST;
  case bdNamErr: return EINVAL;
  case __mac_too_long_err: return ENAMETOOLONG;
  case __mac_loop_err: return ELOOP;
  case tmfoErr: return EMFILE;
  case dskFulErr: case dirFulErr: return ENOSPC;
  case wPrErr: case vLckdErr: case fLckdErr: case permErr: case wrPermErr:
  case -5000: /* afpAccessDenied, on a file server */
    return EACCES;
  case opWrErr: case fBsyErr: return EBUSY;
  case posErr: case paramErr: return EINVAL;
  case rfNumErr: case fnOpnErr: return EBADF;
  case memFullErr: return ENOMEM;
  case wrgVolTypeErr: return ENOTSUP;   /* an HFS call on an MFS volume: no folders */
  case __mac_unimpErr: return ENOSYS;   /* a call that the 64K ROM does not have */
  default: return EIO;
  }
}

#if !defined(__powerpc__)
/* The address of errno, as on PowerPC (where mp.c has it, one per MP task);
   std calls it. On 68k errno is one variable. */
int *__mac_errno_location(void) {
  return &errno;
}
#endif
