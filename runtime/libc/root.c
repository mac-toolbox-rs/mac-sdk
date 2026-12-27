/* The Unix root: a folder of the Mac whose folders bin, etc, home, tmp, usr
 * and var are "/bin", "/etc", ... in POSIX paths, beside the volumes in "/".
 * path.c and dir.c use it. PowerPC only.
 *
 * The folder is the one that the alias "Unix Root" in the system's Preferences
 * folder leads to; an alias still finds a folder that was moved or renamed. The
 * environment variable UNIX_ROOT (the folder's POSIX path) goes before it,
 * and an empty UNIX_ROOT means that there is none. Without a root a program
 * sees the volumes alone, as before.
 *
 * The owner of the Mac has the home "home:NAME" in the root. NAME is that of
 * the first line of "/etc/passwd", which an installer writes, and "mac" without
 * that file.
 *
 * "/home/NAME" of each user of Multiple Users is the folder "Unix" in the
 * user's Documents folder (users.c), since a limited user may write nowhere else
 * that lasts. NAME is the user's name in small letters without spaces. While a
 * limited user is at the Mac, "/tmp" is the system's folder of temporary items.
 *
 * A program with the owner's name in LOGNAME runs for the owner, whoever sits at
 * the Mac: a server that started before the login, and what it starts. One that a
 * server started for another user (mac_spawn_user) runs for that one.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "macos.h"
#include "macspawn.h"
#include "mp.h"

#if defined(__powerpc__)
#include <Aliases.h>
#include <Folders.h>

static struct __mac_root root;
static signed char state;       /* 0: not looked for yet, -1: there is none */

/* The Mac path of folder dir of volume vref, with a ":" at its end. */
int __mac_folder_name(short vref, long dir, Str255 out) {
  CInfoPBRec pb;
  Str255 name;
  unsigned at = 256;
  for (;;) {
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = vref;
    pb.dirInfo.ioFDirIndex = -1;
    pb.dirInfo.ioDrDirID = dir;
    if (FMPB(PBGetCatInfoSync, &pb) != noErr || at < name[0] + 2u)
      return -1;
    out[--at] = ':';
    at -= name[0];
    memcpy(out + at, name + 1, name[0]);
    if (dir == 2 || pb.dirInfo.ioDrParID <= 1)
      break;
    dir = pb.dirInfo.ioDrParID;
  }
  memmove(out + 1, out + at, 256 - at);
  out[0] = (unsigned char)(256 - at);
  return 0;
}

/* The folder of a kind on the system's disk. */
static int folder(OSType kind, short *vref, long *dir) {
  return FindFolder(kOnSystemDisk, kind, kDontCreateFolder, vref, dir) == noErr;
}

/* The user's name as Unix programs expect one: small letters and digits, as
   "boblee" for "Bob Lee". Scripts seldom allow for a space in $HOME. */
void __mac_unix_name(const unsigned char *name, char *out) {
  /* What 0x80 to 0x9F are in Mac Roman, without their accents. */
  static const char plain[] = "aacenouaaaaaaceeeeiiiinooooouuuu";
  unsigned i, n = 0;
  for (i = 1; i <= name[0] && n < sizeof root.user - 2; i++) {
    unsigned char c = name[i];
    if (c >= 'A' && c <= 'Z')
      c += 'a' - 'A';
    else if (c >= 0x80 && c < 0xA0)
      c = (unsigned char)plain[c - 0x80];
    if ((c >= 'a' && c <= 'z') || c == '_' || (n && ((c >= '0' && c <= '9') || c == '-' || c == '.')))
      out[n++] = (char)c;
  }
  if (!n)
    memcpy(out, "user", n = 4);
  out[n] = 0;
  if (strcmp(out, root.owner) == 0)     /* "/home/NAME" is the owner's */
    strcpy(out + n, "2");
}

/* Whether the user who is logged in may write only in a few folders: an
   account with the limited Finder or with Panels. */
/* Offsets in MultiUserGestalt, which is like this from version 3 on (Mac OS 9
   has 6 or 7): giVersion, giIsOn and giUserEnvironment. */
enum { VERSION = 0, IS_ON = 188, ENVIRONMENT = 208, NORMAL_FINDER = 1 };

static int multi_user(int what) {
  static Handle record; /* the system's own, there from its start */
  static int asked;
  short version, value;
  if (!asked) { /* before the first task (__mac_mp_begin): it is a Toolbox call */
    long v;
    record = __mac_gestalt('mfdr', &v) == noErr ? (Handle)v : NULL;
    asked = 1;
  }
  if (!record || !*record)
    return 0;
  memcpy(&version, *record + VERSION, 2);
  if (version < 3)
    return 0;
  memcpy(&value, *record + what, 2);
  return what == IS_ON ? value != 0 : value != NORMAL_FINDER;
}

int __mac_user_limited(void) { return multi_user(ENVIRONMENT); }

/* Whether this Mac asks who logs in. */
int __mac_users_on(void) { return multi_user(IS_ON); }

/* Reads who uses the Mac now: that can change while a program runs. The Folder
   Manager has a folder 'cusr' only when it is a user of Multiple Users, not
   the owner. */
static void read_user(void *unused) {
  CInfoPBRec pb;
  Str255 name;
  const char *known;
  short vref;
  long dir;
  (void)unused;
  root.user[0] = 0;
  root.tmp_path[0] = 0;
  if (!folder('cusr', &vref, &dir))
    return;
  memset(&pb, 0, sizeof pb);
  pb.dirInfo.ioNamePtr = name;
  pb.dirInfo.ioVRefNum = vref;
  pb.dirInfo.ioFDirIndex = -1;
  pb.dirInfo.ioDrDirID = dir;
  if (FMPB(PBGetCatInfoSync, &pb) != noErr)
    return;
  if ((known = __mac_home_account(pb.dirInfo.ioDrDirID)) != NULL)
    strcpy(root.user, known);
  else
    __mac_unix_name(name, root.user);
  if (__mac_user_limited() &&
      FindFolder(kOnSystemDisk, kTemporaryFolderType, kCreateFolder, &vref, &dir) == noErr &&
      __mac_folder_name(vref, dir, name) == 0)
    memcpy(root.tmp_path, name, name[0] + 1u);
}

/* The owner's name, from the first line of etc:passwd in the root. */
static void read_owner(void) {
  HParamBlockRec pb;
  char line[sizeof root.owner];
  unsigned n;
  root.owner[0] = 0;
  memset(&pb, 0, sizeof pb);
  pb.ioParam.ioNamePtr = (StringPtr) "\p:etc:passwd";
  pb.ioParam.ioVRefNum = root.vref;
  pb.ioParam.ioPermssn = fsRdPerm;
  pb.fileParam.ioDirID = root.dir;
  if (FMPB(PBHOpenSync, &pb) != noErr)
    return;
  pb.ioParam.ioBuffer = line;
  pb.ioParam.ioReqCount = sizeof line;
  pb.ioParam.ioPosMode = fsFromStart;
  pb.ioParam.ioPosOffset = 0;
  pb.ioParam.ioActCount = 0;
  FMPB(PBReadSync, &pb);        /* eofErr for a short file */
  for (n = 0; n < (unsigned long)pb.ioParam.ioActCount && line[n] != ':'; n++)
    if ((unsigned char)line[n] <= ' ' || line[n] == '/')
      break;
  if (n && n < (unsigned long)pb.ioParam.ioActCount && line[n] == ':') {
    memcpy(root.owner, line, n);
    root.owner[n] = 0;
  }
  FMPB(PBCloseSync, &pb);
}

static void read_names(void *unused) {
  read_owner();
  __mac_users_begin();
  read_user(unused);
}

static int find(void) {
  const char *s = getenv("UNIX_ROOT");
  CInfoPBRec pb;
  Str255 name;
  if (s) {
    if (!*s || __mac_cat_info(s, &pb, name) != noErr)
      return -1;
  } else {
    FSSpec spec;
    Boolean is_folder, alias;
    long v;
    /* The system's own Preferences folder: the other one is in "Users:NAME"
       for a user of Multiple Users. */
    if (__mac_gestalt('alis', &v) != noErr || !(v & 1) ||
        (!folder('sprf', &spec.vRefNum, &spec.parID) &&
         !folder(kPreferencesFolderType, &spec.vRefNum, &spec.parID)) ||
        FSMakeFSSpec(spec.vRefNum, spec.parID, "\pUnix Root", &spec) != noErr ||
        ResolveAliasFile(&spec, 1, &is_folder, &alias) != noErr || !is_folder)
      return -1;
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = spec.name;
    pb.dirInfo.ioVRefNum = spec.vRefNum;
    pb.dirInfo.ioDrDirID = spec.parID;
    if (FMPB(PBGetCatInfoSync, &pb) != noErr)
      return -1;
    pb.dirInfo.ioVRefNum = spec.vRefNum;
  }
  root.vref = pb.dirInfo.ioVRefNum;
  root.dir = pb.dirInfo.ioDrDirID;
  if (!(pb.dirInfo.ioFlAttrib & 0x10) || root.dir <= 2 || __mac_folder_name(root.vref, root.dir, root.path) < 0)
    return -1;
  read_names(NULL);
  return 1;
}

const struct __mac_root *__mac_root(void) {
  if (!state && !__mac_mp_on_task()) {  /* mp.c calls it before there are tasks */
    int e = errno;
    state = -1;                 /* the paths used meanwhile are Mac's own */
    state = (signed char)find();
    errno = e;
  }
  return state > 0 ? &root : NULL;
}

static void look(void *unused) {
  (void)unused;
  __mac_root();
}

void __mac_root_again(void) {
  state = 0;
  if (__mac_mp_on_task())       /* only the main thread can look for it */
    __mac_blue_call(look, NULL);
}

int __mac_root_name(const char *c, unsigned len, const char **mac) {
  /* The name, and where it leads in the root. The Mac has no symbolic
     links, so bin is usr:bin here and not in the root. */
  static const char names[][2][9] = {{"bin", "usr:bin:"}, {"etc", "etc:"}, {"home", "home:"},
                                     {"tmp", "tmp:"},     {"usr", "usr:"}, {"var", "var:"}};
  unsigned i;
  for (i = 0; i < sizeof names / sizeof *names; i++)
    if (strlen(names[i][0]) == len && memcmp(names[i][0], c, len) == 0) {
      if (mac)
        *mac = names[i][1];
      return 1;
    }
  return 0;
}

const char *__mac_root_nth(unsigned i) {
  static const char list[][5] = {"bin", "etc", "home", "tmp", "usr", "var"};
  return i < sizeof list / sizeof *list ? list[i] : NULL;
}

const unsigned char *__mac_root_tmp(void) { return state > 0 && root.tmp_path[0] ? root.tmp_path : NULL; }
#endif

/* Who this program runs for: a server's session's user, or who is at the Mac,
 * the owner or a user of Multiple Users. */
static void user_entry(struct passwd *pw, char *home, char *name) {
#if defined(__powerpc__)
  const char *s;
  if (__mac_root()) {
    if (__mac_mp_on_task())
      __mac_blue_call(read_names, NULL);
    else
      read_names(NULL);
    s = getenv("LOGNAME");
    if (__mac_session[0])
      strcpy(name, __mac_session);
    else if (root.owner[0] && (!root.user[0] || (s && strcmp(s, root.owner) == 0)))
      strcpy(name, root.owner);
    else if (root.user[0])
      strcpy(name, root.user);
    strcat(strcpy(home, "/home/"), name);
  }
#endif
  memset(pw, 0, sizeof *pw);
  pw->pw_name = name;
  pw->pw_uid = getuid();
  pw->pw_gid = getgid();
  pw->pw_dir = home;
  pw->pw_shell = (char *)"/usr/bin/bash";
}

/* What the strings of a passwd take. */
#define NAME_SIZE 32
#define HOME_SIZE (NAME_SIZE + 6)

int getpwuid_r(uid_t uid, struct passwd *pw, char *buf, size_t size, struct passwd **result) {
  *result = NULL;
  if (uid != getuid())
    return 0;
  if (size < NAME_SIZE + HOME_SIZE)
    return ERANGE;
  strcpy(buf, "mac");
  strcpy(buf + NAME_SIZE, "/");
  user_entry(pw, buf + NAME_SIZE, buf);
  *result = pw;
  return 0;
}

int getpwnam_r(const char *name, struct passwd *pw, char *buf, size_t size, struct passwd **result) {
  int e = getpwuid_r(getuid(), pw, buf, size, result);
  if (*result && strcmp(pw->pw_name, name) != 0) {
#if defined(__powerpc__)
    /* the others who have a home here */
    const struct __mac_root *r = __mac_root();
    if (r && strlen(name) < NAME_SIZE && (strcmp(name, r->owner) == 0 || mac_user_account(name))) {
      strcpy(pw->pw_name, name);
      strcat(strcpy(pw->pw_dir, "/home/"), name);
      return 0;
    }
#endif
    *result = NULL;
  }
  return e;
}

/* macspawn.h */
void mac_unix_root_again(void) {
#if defined(__powerpc__)
  __mac_root_again();
#endif
}

#if defined(__powerpc__)
static void look_for_root(void *r) { *(const struct __mac_root **)r = __mac_root(); }
#endif

const char *mac_unix_root(void) {
  static char path[255 * 3 + 1];
  const struct __mac_root *r;
#if defined(__powerpc__)
  if (__mac_mp_on_task())
    __mac_blue_call(look_for_root, &r);
  else
#endif
    r = __mac_root();
  if (!r)
    return NULL;
  {
    struct __mac_name o = {path, sizeof path, 0, 0x80};
    unsigned i;
    __mac_name_add(&o, '/');
    for (i = 1; i < r->path[0]; i++) {  /* not the last ":" */
      unsigned char c = r->path[i];
      __mac_name_add(&o, c == ':' ? '/' : c == '/' ? ':' : c < 0x80 ? c : __mac_roman_hi[c - 0x80]);
    }
    __mac_name_end(&o);
  }
  return path;
}

static struct passwd the_pw;
static char the_strings[NAME_SIZE + HOME_SIZE];

struct passwd *getpwuid(uid_t uid) {
  struct passwd *r;
  getpwuid_r(uid, &the_pw, the_strings, sizeof the_strings, &r);
  return r;
}

struct passwd *getpwnam(const char *name) {
  struct passwd *r;
  getpwnam_r(name, &the_pw, the_strings, sizeof the_strings, &r);
  return r;
}
