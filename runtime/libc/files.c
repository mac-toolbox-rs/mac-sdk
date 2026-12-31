/* unlink and rename over the File Manager.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "macos.h"
#include "mp.h"
#include <Folders.h>
#include <Gestalt.h>
#include "proc.h"

#define ATTR_DIR 0x10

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

OSErr __mac_delete(StringPtr name) {
  unsigned long g = __mac_replace_gen();
  OSErr err;
  __mac_cat_change_begin(); /* not inside a listing (mp.h) */
  err = h_delete(name);
  __mac_cat_change_end();
  if (err == fnfErr && __mac_replace_overlap(g)) {
    /* a rename replaced the item meanwhile (mp.h) */
    __mac_cat_change_begin();
    err = h_delete(name);
    __mac_cat_change_end();
    __mac_replace_lock(0);
  }
  return err;
}

static int put_away(const char *path);

int unlink(const char *path) {
  CInfoPBRec pb;
  Str255 name;
  OSErr err;
  if (__mac_path_write(path, name, MAC_PATH_FIND | MAC_PATH_LINK) < 0)
    return -1;
  /* The File Manager deletes an empty folder too, and says of another that it is busy. */
  if (__mac_cat_info_link(path, &pb, name) == noErr && (pb.hFileInfo.ioFlAttrib & ATTR_DIR)) {
    errno = EISDIR;
    return -1;
  }
  if (__mac_path_write(path, name, MAC_PATH_FIND | MAC_PATH_LINK) < 0)
    return -1;
  err = __mac_delete(name);
  if (err == fBsyErr && put_away(path) == 0)
    return 0;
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

/* The real vRefNum of the current folder's volume. Outside MP mode the File
   Manager knows it by the number 0. */
static OSErr current_volume(short *vref) {
  WDPBRec pb;
  long dir;
  OSErr err;
  __mac_cwd(vref, &dir);
  if (*vref)
    return noErr;
  memset(&pb, 0, sizeof pb);
  err = PBHGetVolSync(&pb);
  *vref = pb.ioWDVRefNum;
  return err;
}

static int fail(OSErr err) {
  errno = __mac_errno(err);
  return -1;
}

/* ---- rename ---- */

/* Where an item is: a folder (a volume and a directory ID) and a name in
   it. The name may start with a path from that folder, keep bytes long, so
   that a rename in one folder needs no folder ID (the 64K ROM and MFS
   disks have none). */
struct place {
  short vref;
  long dir;
  unsigned keep;
  Str255 name;
};

/* What is at a place: a file's number or a folder's ID, and how many items
   the folder has. */
struct item {
  long id;
  int folder;
  unsigned items;
};

static unsigned leaf_len(const struct place *p) {
  return p->name[0] - p->keep;
}

static int same_leaf(const struct place *a, const struct place *b) {
  return leaf_len(a) == leaf_len(b) && memcmp(a->name + 1 + a->keep, b->name + 1 + b->keep, leaf_len(a)) == 0;
}

/* Changes a place that has a whole path as its name to the path's folder
   and the item's own name. */
static OSErr find_folder(struct place *p) {
  unsigned n = leaf_len(p);
  OSErr err = folder_id(p->name, p->keep, &p->dir);
  if (err == noErr)
    err = names_volume(p->name) ? volume_of(p->name, &p->vref) : current_volume(&p->vref);
  memmove(p->name + 1, p->name + 1 + p->keep, n);
  p->name[0] = (unsigned char)n;
  p->keep = 0;
  return err;
}

static OSErr look(struct place *p, struct item *it) {
  CInfoPBRec pb;
  OSErr err;
  memset(&pb, 0, sizeof pb);
  pb.hFileInfo.ioNamePtr = p->name;
  pb.hFileInfo.ioVRefNum = p->vref;
  if (__mac_has_hfs()) {
    pb.hFileInfo.ioDirID = p->dir;
    err = FMPB(PBGetCatInfoSync, &pb);
  } else {
    err = FMSYNC(PBGetFInfoSync((ParmBlkPtr)&pb)); /* the same fields, for a file */
  }
  it->folder = (pb.hFileInfo.ioFlAttrib & 0x10) != 0;
  it->id = it->folder ? pb.dirInfo.ioDrDirID : pb.hFileInfo.ioDirID;
  it->items = it->folder ? pb.dirInfo.ioDrNmFls : 0;
  if (it->items == 1 && err == noErr && __mac_long_only(p->vref, p->dir, p->name, 0))
    it->items = 0;
  return err;
}

/* Gives the item at p the name of n bytes at leaf, in its folder. p is
   then the item's new place. */
static OSErr name_item(struct place *p, const unsigned char *leaf, unsigned n) {
  HParamBlockRec pb;
  Str255 to;
  OSErr err;
  if (p->keep + n > 255)
    return bdNamErr;
  memcpy(to, p->name, p->keep + 1);
  memcpy(to + 1 + p->keep, leaf, n);
  to[0] = (unsigned char)(p->keep + n);
  if (__mac_has_hfs()) {
    memset(&pb, 0, sizeof pb);
    pb.ioParam.ioNamePtr = p->name;
    pb.ioParam.ioMisc = (Ptr)to;
    pb.fileParam.ioVRefNum = p->vref;
    pb.fileParam.ioDirID = p->dir;
    err = FMPB2(PBHRenameSync, &pb);
  } else {
    err = Rename(p->name, 0, to);
  }
  if (err == noErr)
    memcpy(p->name, to, (size_t)to[0] + 1);
  return err;
}

static OSErr name_as(struct place *p, const struct place *like) {
  return name_item(p, like->name + 1 + like->keep, leaf_len(like));
}

/* Gives the item at p a name that no other item in its folder has:
   "~rename0", "~rename1", ... (one rename runs at a time, so next needs no
   lock). */
static OSErr name_aside(struct place *p) {
  static const char base[] = "~rename";
  enum { base_len = sizeof base - 1 };
  static unsigned next;
  unsigned tries;
  OSErr err = dupFNErr;
  for (tries = 0; err == dupFNErr && tries < 1000; tries++) {
    unsigned char leaf[12];
    unsigned v = next++ % 10000, n = base_len, i;
    memcpy(leaf, base, base_len);
    for (i = v; i >= 10; i /= 10)
      n++;
    for (i = n; i >= base_len; i--) {
      leaf[i] = (unsigned char)('0' + v % 10);
      v /= 10;
    }
    err = name_item(p, leaf, n + 1);
  }
  return err;
}

/* Moves the item at p into the folder dir of its volume. */
static OSErr move(struct place *p, long dir) {
  CMovePBRec pb;
  OSErr err;
  memset(&pb, 0, sizeof pb);
  pb.ioNamePtr = p->name;
  pb.ioVRefNum = p->vref;
  pb.ioDirID = p->dir;
  pb.ioNewName = NULL;
  pb.ioNewDirID = dir;
  err = FMPB2(PBCatMoveSync, &pb);
  if (err == noErr)
    p->dir = dir;
  return err;
}

/* Brings the item at p to the place to, where nothing is. p is always where
   the item is: after an error the item can be under another name or in the
   other folder, and the same call with its first place brings it back. */
static OSErr bring(struct place *p, const struct place *to) {
  OSErr err = noErr;
  unsigned tries;
  if (p->dir == to->dir)
    return same_leaf(p, to) ? noErr : name_as(p, to);
  /* CatMove keeps the name. The item gets its new name in the folder where
     it is, or a free one when another item there has that name. */
  if (!same_leaf(p, to))
    err = name_as(p, to);
  for (tries = 0; tries < 100; tries++) {
    if (err == noErr)
      err = move(p, to->dir);
    if (err != dupFNErr)
      break;
    err = name_aside(p);
  }
  if (err == noErr && !same_leaf(p, to))
    err = name_as(p, to);
  return err;
}

static OSErr delete_item(struct place *p) {
  HParamBlockRec pb;
  (void)__mac_long_only(p->vref, p->dir, p->name, 1);
  if (!__mac_has_hfs())
    return FSDelete(p->name, 0);
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = p->name;
  pb.fileParam.ioVRefNum = p->vref;
  pb.fileParam.ioDirID = p->dir;
  return FMPB(PBHDeleteSync, &pb);
}

/* Within a folder this is the File Manager's Rename. Into another folder
   it is Rename and CatMove (HFS volumes; EXDEV across volumes). As in
   POSIX, an item already at the new path is replaced (a file by a file, an
   empty folder by a folder).

   Mac OS has no call that replaces an item in one step (PBExchangeFiles
   swaps the contents of two files that both stay). So the old item at the
   new path first gets a free name in its folder ("~rename0"), then the
   renamed item takes its place, and only then the old item is deleted.
   When a step fails, the steps before it are undone, and both items are
   again where they were. If that fails too, or the program or the Mac
   stops between two steps, both items are still on the disk, one of them
   perhaps under the free name.

   In MP mode other threads must not see the moment between, and two
   renames onto one path must not mix their steps (a-files runs S3-atomic2:
   readers found the target missing, and renames failed with ENOENT):
   renames are made one at a time under the replace lock, a create waits
   for the lock (__mac_create_begin), and an open, stat or unlink that finds
   no file while a rename was in progress waits for it and looks again
   (mp.h, __mac_replace_overlap). So the steps here must not use
   __mac_cat_info, which would wait for this rename. */
static int rename_locked(const char *from, const char *to);
int rename(const char *from, const char *to) {
  int r;
  __mac_replace_lock(1);
  __mac_cat_change_begin(); /* not inside a listing (mp.h) */
  r = rename_locked(from, to);
  __mac_cat_change_end();
  __mac_replace_lock(0);
  return r;
}

/* The place that a POSIX path names, by its Mac path from the current
   folder. Gives -1 with errno set when it names no item in a folder: an
   empty path, a volume, or a path that ends in "..". */
static int place_of(const char *path, struct place *p) {
  unsigned i;
  if (__mac_path_write(path, p->name, MAC_PATH_RENAME) < 0)
    return -1;
  if (p->name[0] == 0) {
    errno = ENOENT;
    return -1;
  }
  p->keep = 0;
  for (i = 1; i <= p->name[0]; i++)
    if (p->name[i] == ':')
      p->keep = i;
  if (p->keep == p->name[0]) {
    errno = EINVAL;
    return -1;
  }
  if (__mac_user_is_home(p->name)) { /* "/home" is not the user's */
    errno = EACCES;
    return -1;
  }
  __mac_cwd(&p->vref, &p->dir);
  return 0;
}

/* Renames the item at p to the place to in the same folder, where an item
   with the same number is. That is probably the item itself, and the names
   differ in letter case. Rename then changes the case, or gives dupFNErr.
   But a volume of another file system may give two files one number: so
   after dupFNErr the item gets a free name, and an item that is still at
   the new place is another one. Then *two is 1 and nothing has changed. */
static OSErr change_case(struct place *p, struct place *to, int *two) {
  struct place first = *p;
  struct item it;
  OSErr err = name_as(p, to);
  *two = 0;
  if (err != dupFNErr)
    return err;
  err = name_aside(p);
  if (err != noErr)
    return err;
  err = look(to, &it);
  if (err == noErr) {
    *two = 1;
    return name_as(p, &first);
  }
  if (err == fnfErr)
    err = name_as(p, to);
  if (err != noErr)
    name_as(p, &first);
  return err;
}

static int rename_places(struct place src, struct place dst);
static int rename_long(struct place src, const char *from, const char *to);

/* The length of a path's last part; *leaf is where it starts. */
static unsigned leaf_of(const char *path, const char **leaf) {
  const char *end = path + strlen(path), *p;
  while (end > path && end[-1] == '/')
    end--;
  for (p = end; p > path && p[-1] != '/'; p--)
    ;
  *leaf = p;
  return (unsigned)(end - p);
}

/* Tells if a path's last part is a name for longname.c. */
static int long_leaf(const char *path) {
  const char *leaf;
  unsigned len = leaf_of(path, &leaf);
  return __mac_is_long(leaf, len) && (strchr(path, '/') || !strchr(path, ':')) && __mac_long_names();
}

static int rename_locked(const char *from, const char *to) {
  struct place src, dst;
  if (place_of(from, &src) < 0) {
    if (errno == EILSEQ)        /* a name that no item can have */
      errno = ENOENT;
    return -1;
  }
  if (long_leaf(from) || long_leaf(to))
    return rename_long(src, from, to);
  return place_of(to, &dst) < 0 ? -1 : rename_places(src, dst);
}

/* A free name ("~rename00") in the folder of path, as a place. */
static int free_place(const char *path, struct place *p) {
  char tmp[PATH_MAX];
  const char *leaf;
  struct place at;
  struct item it;
  size_t head;
  OSErr err;
  int i;
  leaf_of(path, &leaf);
  head = (size_t)(leaf - path);
  if (head + sizeof "./~rename00" > sizeof tmp) {
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(tmp, path, head);
  if (!head) {
    memcpy(tmp, "./", 2);
    head = 2;
  }
  for (i = 0; i < 100; i++) {
    memcpy(tmp + head, "~rename", 7);
    tmp[head + 7] = (char)('0' + i / 10);
    tmp[head + 8] = (char)('0' + i % 10);
    tmp[head + 9] = 0;
    if (place_of(tmp, p) < 0)
      return -1;
    at = *p;
    err = find_folder(&at);
    if (err == noErr)
      err = look(&at, &it);
    if (err == fnfErr)
      return 0;
    if (err != noErr)
      return fail(err);
  }
  errno = EEXIST;
  return -1;
}

/* Moves the item at p to path, where there is none. An item gets a long
   name in its new folder, by way of a free short name. p is then where the
   item is, also after an error. */
static int put_at(struct place *p, const char *path) {
  struct place at;
  const char *leaf;
  unsigned len = leaf_of(path, &leaf);
  OSErr err;
  if (!long_leaf(path))
    return place_of(path, &at) < 0 ? -1 : rename_places(*p, at);
  if (free_place(path, &at) < 0 || rename_places(*p, at) < 0)
    return -1;
  *p = at;
  err = __mac_long_rename(at.name, leaf, len);
  return err == noErr ? 0 : fail(err);
}

/* rename when the old or the new name has more than 31 characters
   (longname.c). No item can get the alias of another one, not even after
   that one has a new name. So the steps are those above, but each name on
   the way is a free short one, and the undoing gives the long names back. */
static int rename_long(struct place src, const char *from, const char *to) {
  struct place dst, a, b, old, now;
  struct item si, di;
  const char *leaf;
  unsigned len = leaf_of(to, &leaf);
  OSErr err;
  int there, e;
  a = src;
  err = find_folder(&a);
  if (err == noErr)
    err = look(&a, &si);
  if (err != noErr)
    return fail(err);
  if (place_of(to, &dst) == 0) {
    b = dst;
    err = find_folder(&b);
    if (err == noErr && a.vref != b.vref) {
      errno = EXDEV;
      return -1;
    }
    if (err == noErr)
      err = look(&b, &di);
    if (err != noErr && err != fnfErr)
      return fail(err);
    there = err == noErr;
  } else if (errno == ENOENT) {
    there = 0;
  } else {
    return -1;
  }
  if (there && si.folder == di.folder && si.id == di.id && a.dir == b.dir) {
    /* The item itself: perhaps the letter case changes. */
    if (!long_leaf(to))
      return rename_places(src, dst);
    err = __mac_long_rename(src.name, leaf, len);
    return err == noErr ? 0 : fail(err);
  }
  if (there && di.folder != si.folder) {
    errno = di.folder ? EISDIR : ENOTDIR;
    return -1;
  }
  if (there && di.items) {
    errno = ENOTEMPTY;
    return -1;
  }
  if (there && (free_place(to, &old) < 0 || rename_places(dst, old) < 0))
    return -1;
  if (put_at(&src, to) == 0) {
    if (!there)
      return 0;
    a = old;
    err = delete_item(&a);
    if (err == noErr)
      return 0;
    fail(err);
    e = errno;
    if (place_of(to, &now) == 0)
      put_at(&now, from);
  } else {
    /* The undoing in rename_places gives an item with a long name its alias
       as its name, and after the last step the item is in the new folder.
       A long name that no item has gives no place; for a short one, look. */
    e = errno;
    err = noErr;
    if (place_of(from, &now) < 0) {
      err = fnfErr;
    } else if (!long_leaf(from)) {
      err = find_folder(&now);
      if (err == noErr)
        err = look(&now, &si);
    }
    if (err == fnfErr)
      put_at(&src, from);
  }
  if (there)
    put_at(&old, to);
  errno = e;
  return -1;
}

static int rename_places(struct place src, struct place dst) {
  struct place first, old;
  struct item si, di;
  OSErr err;
  int there;
  if (src.keep == dst.keep && memcmp(src.name + 1, dst.name + 1, src.keep) == 0) {
    /* In one folder. Rename gives dupFNErr when an item has the new name.
       It changes nothing then. */
    err = name_as(&src, &dst);
    if (err != dupFNErr)
      return err == noErr ? 0 : fail(err);
  } else {
    err = find_folder(&src);
    if (err == noErr)
      err = find_folder(&dst);
    if (err != noErr)
      return fail(err);
  }
  err = look(&src, &si);
  if (err != noErr)
    return fail(err);
  if (src.vref != dst.vref) {
    errno = EXDEV;
    return -1;
  }
  err = look(&dst, &di);
  if (err != noErr && err != fnfErr)
    return fail(err);
  there = err == noErr;
  if (there && src.dir == dst.dir) {
    if (same_leaf(&src, &dst))
      return 0; /* one item, one name: nothing to do */
    if (si.folder == di.folder && si.id == di.id) {
      int two;
      err = change_case(&src, &dst, &two);
      if (err != noErr)
        return fail(err);
      if (!two)
        return 0;
    }
  }
  if (there && di.folder != si.folder) {
    errno = di.folder ? EISDIR : ENOTDIR;
    return -1;
  }
  if (there && di.items) {
    errno = ENOTEMPTY;
    return -1;
  }
  first = src;
  old = dst;
  err = there ? name_aside(&old) : noErr;
  if (err == fnfErr) { /* another thread has just deleted it */
    there = 0;
    err = noErr;
  }
  if (err != noErr)
    return fail(err);
  err = bring(&src, &dst);
  if (err == noErr && there)
    err = delete_item(&old);
  if (err != noErr) {
    bring(&src, &first);
    if (there)
      name_as(&old, &dst);
    if (err == badMovErr) { /* a folder into a folder inside it */
      errno = EINVAL;
      return -1;
    }
    return fail(err);
  }
  return 0;
}

/* ---- a file that is deleted while it is open ---- */

/* On Unix the name of a deleted file goes at once, and the file when it is
   closed: rustc deletes its lock files so, and mkstemp's callers their files.
   Mac OS deletes no open file. So when this program alone has the file open,
   the file moves to the Temporary Items folder of its volume under a free name
   (without one it stays in its folder), and is deleted after the close (fd.c).
   After a crash the Mac puts what is in that folder in the Trash when it
   starts again. */
enum { AWAY = 128 };
static struct away {
  volatile long used;           /* 1: being filled in, 2: a file */
  struct place p;
} away[AWAY];
volatile long __mac_away;

struct temp_items {
  short vref;
  long dir;
};
static void find_temp_items(void *arg) {
  struct temp_items *t = arg;
  long attr;
  short vref;
  t->dir = 0;
  if (__mac_gestalt(gestaltFindFolderAttr, &attr) == noErr && (attr & 1) &&
      FindFolder(t->vref, kTemporaryFolderType, true, &vref, &t->dir) == noErr && vref != t->vref)
    t->dir = 0;
}

static int put_away(const char *path) {
  struct place p;
  struct item it;
  struct __mac_file_id id;
  struct temp_items t;
  int i, done = -1;
  if (!__mac_has_hfs() || place_of(path, &p) < 0 || find_folder(&p) != noErr || look(&p, &it) != noErr || it.folder)
    return -1;
  id.vref = p.vref;
  id.num = it.id;
  if (!__mac_fd_only_here(&id))
    return -1;
  for (i = 0; i < AWAY; i++) {
    long no = 0;
    if (__atomic_compare_exchange_n(&away[i].used, &no, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      break;
  }
  if (i == AWAY)
    return -1;
  t.vref = p.vref;
  if (__mac_mp_on_task())
    __mac_blue_call(find_temp_items, &t);
  else
    find_temp_items(&t);
  __mac_replace_lock(1);
  __mac_cat_change_begin();
  if (name_aside(&p) == noErr) {
    if (t.dir)
      while (move(&p, t.dir) == dupFNErr && name_aside(&p) == noErr)
        ;
    done = 0;
  }
  __mac_cat_change_end();
  __mac_replace_lock(0);
  if (done == 0) {
    away[i].p = p;
    __atomic_add_fetch(&__mac_away, 1, __ATOMIC_ACQ_REL);
  }
  __atomic_store_n(&away[i].used, done == 0 ? 2 : 0, __ATOMIC_RELEASE);
  return done;
}

void __mac_away_delete(void) {
  int i;
  for (i = 0; i < AWAY; i++) {
    long file = 2;
    OSErr err;
    if (!__atomic_compare_exchange_n(&away[i].used, &file, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      continue;
    __mac_cat_change_begin();
    err = delete_item(&away[i].p);
    __mac_cat_change_end();
    if (err == fBsyErr) {       /* another descriptor has it still */
      __atomic_store_n(&away[i].used, 2, __ATOMIC_RELEASE);
      continue;
    }
    __atomic_sub_fetch(&__mac_away, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&away[i].used, 0, __ATOMIC_RELEASE);
  }
}
