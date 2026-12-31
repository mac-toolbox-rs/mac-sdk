/* What a Mac file has beside its data: the Finder's information, and its name
 * for the Toolbox. The resource fork of a file is the path "file/..namedfork/rsrc" (open).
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

/* The Mac path of a POSIX path as a Pascal string in MacRoman, for a Toolbox
   call: FSMakeFSSpec(0, 0, name, &spec) finds the item. The paths of the C
   library are UTF-8, which the Toolbox does not know. Gives 0, or -1 with
   errno set. */
int mac_pascal_path(const char *path, unsigned char name[256] /* a Str255 */);

/* fcntl(fd, F_GETPATH, buf), as in Mac OS X: puts the full path of the open
   file or folder fd in buf, which has PATH_MAX bytes. */
#ifndef F_GETPATH
#define F_GETPATH 50
#endif

#ifdef __cplusplus
}
#endif
#endif
