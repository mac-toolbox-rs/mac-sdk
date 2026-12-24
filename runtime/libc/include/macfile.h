/* What a Mac file has beside its data: the Finder's information. The
 * resource fork of a file is the path "file/..namedfork/rsrc" (open).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MACFILE_H
#define MACFILE_H
#ifdef __cplusplus
extern "C" {
#endif

/* The Finder's FInfo: the type and the creator (4 bytes each), the flags,
   and the icon's place and window. Threads may call both. They return 0, or
   -1 with errno set. */
int mac_get_finder_info(const char *path, void *info /* 16 bytes */);
int mac_set_finder_info(const char *path, const void *info /* 16 bytes */);

#ifdef __cplusplus
}
#endif
#endif
