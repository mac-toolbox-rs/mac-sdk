/* stat, fstat, lstat, access, chmod, ftruncate, mkdir, rmdir, utime
 * and futimens over the File
 * Manager's catalog calls. A folder is S_IFDIR, a file S_IFREG with the
 * size of its data fork; a locked file has no write permission. The
 * dates are the Mac's, which count local time, given in UTC.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <OSUtils.h>
#include "macos.h"
#include "mp.h"

/* The special times of futimens, when the C library does not have them. */
#ifndef UTIME_NOW
#define UTIME_NOW ((1L << 30) - 1L)
#define UTIME_OMIT ((1L << 30) - 2L)
#endif

/* Seconds from 1904-01-01 to 1970-01-01. */
#define MAC_EPOCH 2082844800UL

/* utime, or with follow 0 the same of a symbolic link itself (at.c). */
int __mac_utime(const char *path, const struct utimbuf *times, int follow);

/* The catalog flag of a folder, and of a locked file. */
#define ATTR_DIR 0x10
#define ATTR_LOCKED 0x01

/* Converts a Mac date (local seconds since 1904) to a UTC time_t. */
long long __mac_date_to_time(unsigned long date) {
  return (long long)date - (long long)MAC_EPOCH - __mac_gmt_delta();
}

/* Converts a UTC time_t to a Mac date (local seconds since 1904). */
unsigned long __mac_time_to_date(long long t) {
  return (unsigned long)(t + (long long)MAC_EPOCH + __mac_gmt_delta());
}

/* The current time as a Mac date, from the counter that the File Manager
   takes its dates from. time() counts from the second in which the program
   started and can be nearly one behind: a file dated with it would be older
   than one that was written before. A task may not call GetDateTime, but it
   can read the counter (the low-memory global Time). */
static unsigned long date_now(void) {
  unsigned long date;
#if defined(__powerpc__)
  if (__mac_mp_on_task())
    return *(volatile unsigned long *)0x020C;
#endif
  GetDateTime(&date);
  return date;
}

/* Gives the reference number of the volume that the full Mac path name
   starts with, or 0 when name is not a full path or the volume is not
   found. */
short __mac_volume_of(const Str255 name) {
  HParamBlockRec vp;
  Str255 vol;
  unsigned n = 0;
  if (name[0] == 0 || name[1] == ':')
    return 0;                   /* a name in the current folder */
  while (n < name[0] && name[n + 1] != ':')
    n++;
  if (n == name[0])
    return 0;                   /* no ':': a name in the current folder */
  memcpy(vol + 1, name + 1, n + 1);   /* "Volume:" */
  vol[0] = (unsigned char)(n + 1);
  memset(&vp, 0, sizeof vp);
  vp.volumeParam.ioNamePtr = vol;
  vp.volumeParam.ioVolIndex = -1;     /* find the volume by its name */
  if (FMPB(PBHGetVInfoSync, &vp) != noErr)
    return 0;
  return vp.volumeParam.ioVRefNum;
}

/* Gets the catalog information of the item at a POSIX path into pb.
   name holds the Mac name that pb points to. Returns the File Manager
   result. pb's volume reference number is the item's volume, also for
   a full path: GetCatInfo does not set it, and 0 is the current
   volume, which can be another one. */
static OSErr info_of(const char *path, CInfoPBRec *pb, Str255 name) {
  OSErr err;
  short vref;
  long dir;
  int is;
  memset(pb, 0, sizeof *pb);
  if ((is = __mac_is_root(path)) != 0) {    /* a folder, with the startup disk's dates */
    HParamBlockRec vp;
    name[0] = 0;
    memset(&vp, 0, sizeof vp);
    vp.volumeParam.ioVolIndex = 1;
    if (FMPB(PBHGetVInfoSync, &vp) == noErr) {
      pb->dirInfo.ioDrCrDat = vp.volumeParam.ioVCrDate;
      pb->dirInfo.ioDrMdDat = vp.volumeParam.ioVLsMod;
    }
    pb->dirInfo.ioFlAttrib = ATTR_DIR;
    pb->dirInfo.ioDrDirID = ROOT_ID(is);
    return noErr;
  }
  if (path[0] == 0 || (path[0] == '.' && path[1] == 0)) {
    /* The current folder itself. */
    if (!__mac_has_hfs())
      return __mac_unimpErr;
    name[0] = 0;
    pb->dirInfo.ioNamePtr = name;
    pb->dirInfo.ioFDirIndex = -1;
  } else {
    if (__mac_path_for(path, name, MAC_PATH_FIND | MAC_PATH_PLAIN) < 0)
      return errno == ENOENT ? fnfErr : errno == EACCES ? permErr : errno == ENAMETOOLONG ? __mac_too_long_err : bdNamErr;
    pb->hFileInfo.ioNamePtr = name;
  }
  if (!__mac_has_hfs()) {
    /* The 64K ROM has no catalog calls. GetFileInfo, which MFS has, fills
       the start of the record in the same places. */
    return FMSYNC(PBGetFInfoSync((ParmBlkPtr)pb));
  }
  /* Relative names start at the library's current folder (mp.h; 0 and 0,
     the default folder, outside MP mode). */
  __mac_cwd(&vref, &dir);
  pb->hFileInfo.ioVRefNum = vref;
  pb->dirInfo.ioDrDirID = dir;
  {
    unsigned long g = __mac_replace_gen();
    err = FMPB(PBGetCatInfoSync, pb);
    if (err == fnfErr && __mac_replace_overlap(g)) {
      /* a rename replaced the item meanwhile (mp.h) */
      pb->hFileInfo.ioVRefNum = vref;
      pb->dirInfo.ioDrDirID = dir;
      err = FMPB(PBGetCatInfoSync, pb);
      __mac_replace_lock(0);
    }
  }
  if (err == noErr) {
    short vol = __mac_volume_of(name);
    if (vol)
      pb->hFileInfo.ioVRefNum = vol;
  }
  return err;
}

/* The same after the links in path are replaced (link.c). */
static __attribute__((noinline)) OSErr linked_info(const char *path, CInfoPBRec *pb, Str255 name, int follow, OSErr err) {
  char linked[PATH_MAX];
  const char *p = __mac_follow(path, linked, follow);
  if (!p)
    return errno == ELOOP ? __mac_loop_err : errno == ENAMETOOLONG ? __mac_too_long_err : fnfErr;
  return p == path ? err : info_of(p, pb, name);
}

static int is_link(const CInfoPBRec *pb) {
  return !(pb->hFileInfo.ioFlAttrib & ATTR_DIR) && IS_LINK(pb->hFileInfo.ioFlFndrInfo);
}

OSErr __mac_cat_info(const char *path, CInfoPBRec *pb, Str255 name) {
  OSErr err = info_of(path, pb, name);
  if (err == fnfErr || err == dirNFErr)
    return linked_info(path, pb, name, 1 | LINK_MISSING, err);
  return err == noErr && is_link(pb) ? linked_info(path, pb, name, 1, err) : err;
}

OSErr __mac_cat_info_link(const char *path, CInfoPBRec *pb, Str255 name) {
  OSErr err = info_of(path, pb, name);
  size_t n = strlen(path);
  if (err == fnfErr || err == dirNFErr)
    return linked_info(path, pb, name, LINK_MISSING, err);
  return err == noErr && n && path[n - 1] == '/' && is_link(pb) ? linked_info(path, pb, name, 1, err) : err;
}

/* Gets the FCB information of the open file ref, and its name. */
OSErr __mac_fcb_info(short ref, FCBPBRec *fcb, Str255 name) {
  OSErr err;
  CInfoPBRec pb;
  short i;
  if (!__mac_has_hfs())
    return __mac_unimpErr;      /* the 64K ROM has no GetFCBInfo */
  memset(fcb, 0, sizeof *fcb);
  name[0] = 0;
  fcb->ioNamePtr = name;
  fcb->ioRefNum = ref;
  err = FMPB(PBGetFCBInfoSync, fcb);
  if (err != noErr || name[0] != 0)
    return err;
  /* An MFS volume gives no name. Its folder is the volume, so look at the
     volume's files, by index, for the one with this file number. */
  for (i = 1;; i++) {
    memset(&pb, 0, sizeof pb);
    pb.hFileInfo.ioNamePtr = name;
    pb.hFileInfo.ioVRefNum = fcb->ioFCBVRefNum;
    pb.hFileInfo.ioFDirIndex = i;
    if (FMPB(PBGetCatInfoSync, &pb) != noErr) {
      name[0] = 0;
      return fnfErr;
    }
    if (pb.hFileInfo.ioDirID == fcb->ioFCBFlNm)   /* ioDirID is the file number here */
      return noErr;
  }
}

/* Fills st from the catalog information in pb. */
static void fill_stat(const CInfoPBRec *pb, struct stat *st) {
  unsigned long cr, md;
  memset(st, 0, sizeof *st);
  st->st_dev = (dev_t)(unsigned short)pb->hFileInfo.ioVRefNum;
  st->st_nlink = 1;
  st->st_blksize = 512;
  if (pb->hFileInfo.ioFlAttrib & ATTR_DIR) {
    st->st_mode = S_IFDIR | 0755;
    st->st_ino = (ino_t)pb->dirInfo.ioDrDirID;
    cr = pb->dirInfo.ioDrCrDat;
    md = pb->dirInfo.ioDrMdDat;
  } else {
    OSType type = pb->hFileInfo.ioFlFndrInfo.fdType;
    st->st_mode = (type == 'fifo' ? S_IFIFO : is_link(pb) ? S_IFLNK : S_IFREG) |
                  ((pb->hFileInfo.ioFlAttrib & ATTR_LOCKED) ? 0444 : 0644);
    if (type == 'APPL' || type == 'appe' || (pb->hFileInfo.ioFlFndrInfo.fdFlags & MAC_EXEC))
      st->st_mode |= 0111;
    st->st_ino = (ino_t)pb->hFileInfo.ioDirID;
    st->st_size = pb->hFileInfo.ioFlLgLen;
    st->st_blocks = (pb->hFileInfo.ioFlPyLen + 511) / 512;
    cr = pb->hFileInfo.ioFlCrDat;
    md = pb->hFileInfo.ioFlMdDat;
  }
  st->st_mtim.tv_sec = (time_t)__mac_date_to_time(md);
  st->st_atim.tv_sec = st->st_mtim.tv_sec;
  st->st_ctim.tv_sec = (time_t)__mac_date_to_time(cr);
}

/* Sets errno from a File Manager error and returns -1. */
static int fail(OSErr err) {
  errno = __mac_errno(err);
  return -1;
}

static int stat_with(OSErr (*info)(const char *, CInfoPBRec *, Str255), const char *path, struct stat *st) {
  CInfoPBRec pb;
  Str255 name;
  OSErr err;
  if (strcmp(path, "/dev/null") == 0 || strcmp(path, "/dev/tty") == 0) {
    memset(st, 0, sizeof *st);  /* open has them, the disk does not */
    st->st_mode = S_IFCHR | 0666;
    return 0;
  }
  err = info(path, &pb, name);
  if (err != noErr)
    return fail(err);
  if (pb.hFileInfo.ioVRefNum == 0 && __mac_has_hfs()) {
    /* A name in the default folder: the File Manager leaves the 0 that asked
       for it. Give the volume's own number, as fstat does. */
    HParamBlockRec vol;
    memset(&vol, 0, sizeof vol);
    if (FMPB(PBHGetVInfoSync, &vol) == noErr)
      pb.hFileInfo.ioVRefNum = vol.volumeParam.ioVRefNum;
  }
  fill_stat(&pb, st);
  return 0;
}

/* Gets the information of the file or folder at path. */
int stat(const char *restrict path, struct stat *restrict st) { return stat_with(__mac_cat_info, path, st); }

/* The same of a symbolic link itself (link.c). An alias of the Finder is a file. */
int lstat(const char *restrict path, struct stat *restrict st) { return stat_with(__mac_cat_info_link, path, st); }

/* Gets the information of an open file. A console descriptor is a
   character device. */
int fstat(int fd, struct stat *st) {
  FCBPBRec fcb;
  CInfoPBRec pb;
  Str255 name;
  OSErr err;
  short ref;
  if (__mac_fd_console(fd)) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFCHR | 0666;
    return 0;
  }
  if (__mac_fd_ops(fd)) {
    if (S_ISDIR(__mac_fd_ops(fd)->mode))
      return __mac_folder_stat(fd, st);
    memset(st, 0, sizeof *st);
    st->st_mode = __mac_fd_ops(fd)->mode | 0600;
    st->st_blksize = 512;
    return 0;
  }
  ref = __mac_fd_ref(fd);
  if (!ref) {
    errno = EBADF;
    return -1;
  }
  err = __mac_fcb_info(ref, &fcb, name);
  if (err != noErr)
    return fail(err);
  memset(&pb, 0, sizeof pb);
  pb.hFileInfo.ioNamePtr = name;
  pb.hFileInfo.ioVRefNum = fcb.ioFCBVRefNum;
  pb.hFileInfo.ioDirID = fcb.ioFCBParID;
  err = FMPB(PBGetCatInfoSync, &pb);
  if (err != noErr)
    return fail(err);
  fill_stat(&pb, st);
  /* The size of the open file, with what is not yet written out. */
  st->st_size = fcb.ioFCBEOF;
  return 0;
}

/* Sets the length of the data fork of an open file. */
int ftruncate(int fd, off_t length) {
  short ref = __mac_fd_ref(fd);
  OSErr err;
  if (!ref) {
    errno = EBADF;
    return -1;
  }
  if (length < 0 || length > 0x7FFFFFFF) {
    errno = EINVAL;
    return -1;
  }
  {
    ParamBlockRec eb;
    memset(&eb, 0, sizeof eb);
    eb.ioParam.ioRefNum = ref;
    eb.ioParam.ioMisc = (Ptr)(long)length;
    err = FMPB(PBSetEOFSync, &eb);
  }
  return err == noErr ? 0 : fail(err);
}

/* Makes a folder. The Mac has no permissions, so mode is not used. */
int mkdir(const char *path, mode_t mode) {
  HParamBlockRec pb;
  Str255 name;
  OSErr err;
  int made;
  (void)mode;
  if (__mac_is_root(path)) {
    errno = EEXIST;
    return -1;
  }
  made = __mac_path_write(path, name, MAC_PATH_FOLDER);
  if (made)
    return made < 0 ? -1 : 0;
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = name;
  __mac_cwd(&pb.fileParam.ioVRefNum, &pb.fileParam.ioDirID);
  __mac_create_begin(); /* not inside a listing or a rename (mp.h) */
  err = __mac_has_hfs() ? FMPB(PBDirCreateSync, &pb) : wrgVolTypeErr;   /* the 64K ROM has no folders */
  __mac_create_end();
  if (err == dupFNErr) {
    errno = EEXIST;
    return -1;
  }
  return err == noErr ? 0 : fail(err);
}

/* Deletes an empty folder. */
int rmdir(const char *path) {
  CInfoPBRec pb;
  Str255 name;
  short vref;
  long dir;
  OSErr err = __mac_cat_info_link(path, &pb, name);
  if (err != noErr)
    return fail(err);
  if (!(pb.hFileInfo.ioFlAttrib & ATTR_DIR)) {
    errno = ENOTDIR;
    return -1;
  }
  if (__mac_path_write(path, name, MAC_PATH_FIND | MAC_PATH_LINK) < 0)
    return -1;
  __mac_cwd(&vref, &dir);
  (void)__mac_long_only(vref, dir, name, 1);
  err = __mac_delete(name);
  if (err == fBsyErr) {
    errno = ENOTEMPTY;
    return -1;
  }
  if (err != noErr)
    return fail(err);
  return 0;
}

/* Sets the modification date of a file or folder: to times->modtime,
   or to the current time when times is NULL. */
int utime(const char *path, const struct utimbuf *times) { return __mac_utime(path, times, 1); }

int __mac_utime(const char *path, const struct utimbuf *times, int follow) {
  CInfoPBRec pb;
  Str255 name;
  unsigned long date, g = __mac_replace_gen();
  OSErr err = (follow ? __mac_cat_info : __mac_cat_info_link)(path, &pb, name);
  if (err != noErr)
    return fail(err);
  if (__mac_is_root(path)) {
    errno = EPERM;
    return -1;
  }
  if (name[0] && __mac_user_item(name, 1) < 0)
    return -1;
  if (times) {
    date = __mac_time_to_date(times->modtime);
  } else {
    date = date_now();
  }
  if (pb.hFileInfo.ioFlAttrib & ATTR_DIR)
    pb.dirInfo.ioDrMdDat = date;
  else
    pb.hFileInfo.ioFlMdDat = date;
  /* GetCatInfo put the item's own ID in ioDirID. With a name, SetCatInfo
     must find the item as GetCatInfo did: the name, relative to the
     current folder. Without a name (the current folder), the folder's own
     ID names it. */
  if (name[0] != 0) {
    short vref;
    long dir;
    __mac_cwd(&vref, &dir);
    pb.hFileInfo.ioDirID = dir;
  }
  pb.hFileInfo.ioFDirIndex = 0;
  err = __mac_has_hfs() ? FMPB(PBSetCatInfoSync, &pb) : __mac_unimpErr;   /* not in the 64K ROM */
  if (err == fnfErr && __mac_replace_overlap(g)) {
    /* a rename replaced the item meanwhile (mp.h) */
    err = FMPB(PBSetCatInfoSync, &pb);
    __mac_replace_lock(0);
  }
  return err == noErr ? 0 : fail(err);
}

/* Tells if the file or folder at path exists and, for W_OK, if it is
   not locked. The Mac has no other permissions. */
int access(const char *path, int mode) {
  CInfoPBRec pb;
  Str255 name;
  OSErr err = __mac_cat_info(path, &pb, name);
  if (err != noErr)
    return fail(err);
  if ((mode & W_OK) && (pb.hFileInfo.ioFlAttrib & ATTR_LOCKED)) {
    errno = EACCES;
    return -1;
  }
  if ((mode & W_OK) && name[0] && !__mac_is_root(path) && __mac_user_item(name, 1) < 0)
    return -1;
  return 0;
}

/* Locks a file when mode has no write permission, and unlocks it
   otherwise. A folder cannot be locked here. Marks it as one to run
   (MAC_EXEC), or not: an unlocked file, so that comes before the lock. */
int chmod(const char *path, mode_t mode) {
  CInfoPBRec pb;
  Str255 name;
  unsigned long g = __mac_replace_gen();
  OSErr err = __mac_cat_info(path, &pb, name);
  if (err != noErr)
    return fail(err);
  if (pb.hFileInfo.ioFlAttrib & ATTR_DIR)
    return 0;
  {
    HParamBlockRec hp;
    if (__mac_path_write(path, name, MAC_PATH_FIND) < 0)
      return -1;
    memset(&hp, 0, sizeof hp);
    hp.fileParam.ioNamePtr = name;
    __mac_cwd(&hp.fileParam.ioVRefNum, &hp.fileParam.ioDirID);
    if (!(pb.hFileInfo.ioFlFndrInfo.fdFlags & MAC_EXEC) != !(mode & 0111)) {
      HParamBlockRec un = hp;
      if (pb.hFileInfo.ioFlAttrib & ATTR_LOCKED)
        FMPB(PBHRstFLockSync, &un);
      __mac_set_exec(name, (mode & 0111) != 0);
    }
    err = (mode & 0222) ? FMPB(PBHRstFLockSync, &hp) : FMPB(PBHSetFLockSync, &hp);
    if (err == fnfErr && __mac_replace_overlap(g)) {
      /* a rename replaced the file meanwhile (mp.h) */
      err = (mode & 0222) ? FMPB(PBHRstFLockSync, &hp) : FMPB(PBHSetFLockSync, &hp);
      __mac_replace_lock(0);
    }
  }
  return err == noErr ? 0 : fail(err);
}

/* Sets the modification date of an open file from times[1] (the access
   date times[0] does not exist on the Mac). NULL or UTIME_NOW sets the
   current time; UTIME_OMIT keeps the date. */
int futimens(int fd, const struct timespec times[2]) {
  FCBPBRec fcb;
  CInfoPBRec pb;
  Str255 name;
  unsigned long date;
  OSErr err;
  short ref = __mac_fd_ref(fd);
  if (!ref) {
    errno = EBADF;
    return -1;
  }
  if (times && times[1].tv_nsec == UTIME_OMIT)
    return 0;
  err = __mac_fcb_info(ref, &fcb, name);
  if (err != noErr)
    return fail(err);
  memset(&pb, 0, sizeof pb);
  pb.hFileInfo.ioNamePtr = name;
  pb.hFileInfo.ioVRefNum = fcb.ioFCBVRefNum;
  pb.hFileInfo.ioDirID = fcb.ioFCBParID;
  err = FMPB(PBGetCatInfoSync, &pb);
  if (err != noErr)
    return fail(err);
  if (times && times[1].tv_nsec != UTIME_NOW)
    date = __mac_time_to_date(times[1].tv_sec);
  else
    date = date_now();
  pb.hFileInfo.ioFlMdDat = date;
  pb.hFileInfo.ioDirID = fcb.ioFCBParID;
  pb.hFileInfo.ioFDirIndex = 0;
  err = FMPB(PBSetCatInfoSync, &pb);
  return err == noErr ? 0 : fail(err);
}
