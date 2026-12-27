/* The users of Multiple Users: their homes, and programs that run for one of
 * them.
 *
 * "/home/NAME" of a user is the folder "Unix" in the user's Documents folder
 * (root.c says why). The accounts are the folders in "Users" that have a
 * Documents folder, which Mac OS makes at a user's first login. They are looked
 * for when a path or getpwnam first needs them: most programs never do.
 *
 * Mac OS has one user at a time, and a program can do all that this user can.
 * A server can start programs for another user, though (mac_spawn_user), while
 * the owner uses the Mac. Who a program runs for is in a table in the system
 * heap, beside its entry in the table of processes, and not in its environment,
 * which it could change. What it starts runs for the same user.
 *
 * For such a program the library itself keeps the users apart:
 *   - the homes of others, and the system's Preferences folder (keys and
 *     accounts), can't be read;
 *   - only the user's own folder, "/tmp" and Shared Documents can be written;
 *   - programs run from these places and from the Unix root;
 *   - it can't signal another user's program, or open Mac applications.
 * This is the library's rule, not the Mac's, which has no protected memory: it
 * stops mistakes, and not a program that calls the File Manager itself.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "macos.h"
#include "macspawn.h"
#include "mp.h"

#if defined(__powerpc__)
#include <Folders.h>
#include <Memory.h>
#include "proc.h"

/* ---- the accounts ---- */

struct home {
  char name[32];                /* as root.c's unix_name gives it */
  unsigned char account[32];    /* the folder in "Users" */
  long dir, docs;               /* its ID, and its Documents folder's */
};
struct homes {
  int n;
  struct home of[1];
};

enum { MOST = 200 };
static struct homes *volatile homes;    /* a new list replaces it; old ones stay */
/* On the main thread, before there are tasks (__mac_users_begin). */
static short users_vref;                /* the folder "Users"; 0: there is none */
static long users_dir, shared_dir;
static Str255 users_path;
static unsigned char docs_name[32];     /* "Documents", in the system's language */

static int folder(OSType kind, short *vref, long *dir) {
  return FindFolder(kOnSystemDisk, kind, kDontCreateFolder, vref, dir) == noErr;
}

/* The item name in folder dir, or the folder dir itself (index is -1). */
static OSErr item(short vref, long dir, unsigned char *name, short index, CInfoPBRec *pb) {
  memset(pb, 0, sizeof *pb);
  pb->dirInfo.ioNamePtr = name;
  pb->dirInfo.ioVRefNum = vref;
  pb->dirInfo.ioFDirIndex = index;
  pb->dirInfo.ioDrDirID = dir;
  return FMPB(PBGetCatInfoSync, pb);
}

void __mac_users_begin(void) {
  CInfoPBRec pb;
  Str255 name;
  short vref;
  long dir;
  users_vref = 0;
  shared_dir = 0;
  homes = NULL;
  if (!folder('usrs', &vref, &dir) || __mac_folder_name(vref, dir, users_path) < 0)
    return;
  users_dir = dir;
  users_vref = vref;
  if (folder('sdat', &vref, &dir) && vref == users_vref)
    shared_dir = dir;
  memcpy(docs_name, "\011Documents", 10);
  if (folder('docs', &vref, &dir) && item(vref, dir, name, -1, &pb) == noErr && name[0] < sizeof docs_name)
    memcpy(docs_name, name, name[0] + 1u);
}

static struct homes *read_homes(void) {
  struct homes *h = malloc(sizeof *h);
  CInfoPBRec pb;
  Str255 name, docs;
  short i;
  int k, twice;
  if (!h)
    return NULL;
  h->n = 0;
  for (i = 1; h->n < MOST && item(users_vref, users_dir, name, i, &pb) == noErr; i++) {
    long dir = pb.dirInfo.ioDrDirID;
    struct homes *more;
    struct home *a;
    if (!(pb.dirInfo.ioFlAttrib & 0x10) || dir == shared_dir)
      continue;
    memcpy(docs, docs_name, sizeof docs_name);
    if (item(users_vref, dir, docs, 0, &pb) != noErr || !(pb.dirInfo.ioFlAttrib & 0x10))
      continue;
    more = realloc(h, sizeof *h + (size_t)h->n * sizeof *a);
    if (!more)
      break;
    h = more;
    a = &h->of[h->n];
    memset(a, 0, sizeof *a);
    a->dir = dir;
    a->docs = pb.dirInfo.ioDrDirID;
    memcpy(a->account, name, name[0] < sizeof a->account ? name[0] + 1u : sizeof a->account);
    __mac_unix_name(name, a->name);
    /* "Ann Lee" and "AnnLee": the second is annlee2 */
    for (twice = 2, k = 0; k < h->n && twice < 10; k++)
      if (strcmp(h->of[k].name, a->name) == 0) {
        size_t len = strlen(a->name);
        if (twice > 2)
          len--;
        a->name[len] = (char)('0' + twice++);
        a->name[len + 1] = 0;
        k = -1;
      }
    h->n++;
  }
  return h;
}

/* The accounts; with again, those of now, for one that runs for long. */
static const struct homes *accounts(int again) {
  struct homes *h = homes, *now;
  int e = errno;
  if (users_vref && (!h || again) && (now = read_homes()) != NULL) {
    if (h && h->n == now->n && memcmp(h, now, sizeof *h + (size_t)(h->n - (h->n > 0)) * sizeof *h->of) == 0)
      free(now);
    else
      homes = h = now;
  }
  errno = e;
  return h;
}

static const struct home *home_of(const char *name, size_t len, int again) {
  const struct homes *h = accounts(again);
  int i;
  for (i = 0; h && i < h->n; i++)
    if (strlen(h->of[i].name) == len && memcmp(h->of[i].name, name, len) == 0)
      return &h->of[i];
  return NULL;
}

int __mac_home_path(const char *name, unsigned len, Str255 out) {
  const struct home *a = home_of(name, len, 0);
  unsigned n;
  if (!a || (n = users_path[0]) + a->account[0] + docs_name[0] + 7u > 255)
    return 0;
  memcpy(out, users_path, n + 1);
  memcpy(out + n + 1, a->account + 1, a->account[0]);
  n += a->account[0];
  out[++n] = ':';
  memcpy(out + n + 1, docs_name + 1, docs_name[0]);
  n += docs_name[0];
  memcpy(out + n + 1, ":Unix:", 6);
  out[0] = (unsigned char)(n + 6);
  return 1;
}

const char *__mac_home_name(short vref, long parent, const unsigned char *name) {
  const struct homes *h;
  int i;
  if (!users_vref || vref != users_vref || memcmp(name, "\004Unix", 5) != 0)
    return NULL;
  h = accounts(0);
  for (i = 0; h && i < h->n; i++)
    if (h->of[i].docs == parent)
      return h->of[i].name;
  return NULL;
}

int __mac_in_home(void) {
  static long home;             /* the folder's ID; -1: there is none */
  const struct __mac_root *r;
  short vref;
  long dir;
  int e = errno;
  if (!users_vref || !(r = __mac_root()))
    return 0;
  __mac_folder_now(&vref, &dir);
  if (vref != r->vref)
    return 0;
  if (!home) {
    CInfoPBRec pb;
    Str255 name;
    memcpy(name, "\004home", 5);
    home = item(r->vref, r->dir, name, 0, &pb) == noErr ? pb.dirInfo.ioDrDirID : -1;
    errno = e;
  }
  return dir == home;
}

const char *__mac_home_nth(int i) {
  const struct homes *h = accounts(i == 0);
  return h && i < h->n ? h->of[i].name : NULL;
}

const char *__mac_home_account(long dir) {
  const struct homes *h = accounts(0);
  int i;
  for (i = 0; h && i < h->n; i++)
    if (h->of[i].dir == dir)
      return h->of[i].name;
  return NULL;
}

/* ---- who a program runs for ---- */

/* A table of its own: programs built before it know struct sh_table as it is. */
#define SH_USER_SELECTOR 'cRpu'
#define SH_USER_MAGIC 0x63527531UL /* 'cRu1' */
struct sh_users {
  unsigned long magic;
  char of[SH_PROCS][32];        /* by the index in sh_table.procs; "": who uses the Mac */
};
static struct sh_users *table;
char __mac_session[32];
static char spawn_as[32];

static struct sh_users *users(int make) {
  struct sh_users *t;
  long v;
  if (table)
    return table;
  if (__mac_gestalt(SH_USER_SELECTOR, &v) == noErr && v) {
    if (((struct sh_users *)v)->magic == SH_USER_MAGIC)
      table = (struct sh_users *)v;
    return table;
  }
  if (!make || !(t = (struct sh_users *)NewPtrSysClear(sizeof *t)))
    return NULL;
  t->magic = SH_USER_MAGIC;
  if (__mac_gestalt_new(SH_USER_SELECTOR, (long)t) != noErr) {
    DisposePtr((Ptr)t);
    return NULL;
  }
  return table = t;
}

/* For the program that is started at index i: 0, or -1 when it can't be said
   who it runs for, and it must not start. */
int __mac_user_give(int i) {
  const char *name = __mac_session[0] ? __mac_session : spawn_as;
  struct sh_users *t = users(name[0] != 0);
  if (t)
    strcpy(t->of[i], name);
  return t || !name[0] ? 0 : -1;
}

/* The folders that the check below knows. */
static long own_dir, prefs_dir, temp_dir, home_dir, tmp_dir;
static short prefs_vref, temp_vref;
static Str255 own_path;                 /* the first one's Mac path, with ":" at the end */

/* For the program at index i, on the main thread, when it starts. */
void __mac_user_take(int i) {
  const struct __mac_root *r;
  const struct home *a;
  CInfoPBRec pb;
  Str255 name;
  struct sh_users *t = users(0);
  if (!t || !t->of[i][0])
    return;
  memcpy(__mac_session, t->of[i], sizeof __mac_session);
  __mac_session[sizeof __mac_session - 1] = 0;
  r = __mac_root();
  a = home_of(__mac_session, strlen(__mac_session), 0);
  own_dir = a ? a->dir : 0;
  if (a && users_path[0] + a->account[0] < 255) {
    memcpy(own_path, users_path, users_path[0] + 1u);
    memcpy(own_path + own_path[0] + 1, a->account + 1, a->account[0]);
    own_path[0] += a->account[0] + 1;
    own_path[own_path[0]] = ':';
  }
  if (!folder('sprf', &prefs_vref, &prefs_dir))
    folder(kPreferencesFolderType, &prefs_vref, &prefs_dir);
  folder(kTemporaryFolderType, &temp_vref, &temp_dir);
  memcpy(name, "\004home", 5);
  if (r && item(r->vref, r->dir, name, 0, &pb) == noErr)
    home_dir = pb.dirInfo.ioDrDirID;
  memcpy(name, "\003tmp", 4);
  if (r && item(r->vref, r->dir, name, 0, &pb) == noErr)
    tmp_dir = pb.dirInfo.ioDrDirID;
}

const char *mac_process_user(pid_t pid) {
  struct sh_table *t = __mac_sh_table(0);
  struct sh_users *u = users(0);
  int i;
  for (i = 0; t && u && i < SH_PROCS; i++)
    if (t->procs[i].state && t->procs[i].pid == (unsigned long)pid)
      return u->of[i];
  return "";
}

int __mac_user_may_signal(long pid) {
  return !__mac_session[0] || strcmp(mac_process_user(pid), __mac_session) == 0;
}

/* ---- the check ---- */

enum { CLOSED = 1, SEEN, UNIX, OPEN };  /* what a user may do in a folder */

static struct {
  long dir;
  short vref;
  short zone;
} known[64];
static volatile long known_lock;

/* Goes up from a folder to the first that says what may be done in it. A folder
   keeps its ID when it is moved or renamed, and a user can only move folders
   between places that are open to them, so what was found stays true. */
static int zone(short vref, long dir) {
  const struct __mac_root *r = __mac_root();
  unsigned slot = (unsigned)(dir ^ dir >> 6) % (sizeof known / sizeof *known);
  long at = dir;
  int z = 0;
  __mac_ll_lock(&known_lock);
  if (known[slot].dir == dir && known[slot].vref == vref)
    z = known[slot].zone;
  __mac_ll_unlock(&known_lock);
  while (!z) {
    CInfoPBRec pb;
    Str255 name;
    if (vref == users_vref && own_dir && at == own_dir)
      z = OPEN;
    else if (vref == users_vref && shared_dir && at == shared_dir)
      z = OPEN;
    else if (r && vref == r->vref && tmp_dir && at == tmp_dir)
      z = OPEN;
    else if (temp_dir && vref == temp_vref && at == temp_dir)
      z = OPEN;
    else if (prefs_dir && vref == prefs_vref && at == prefs_dir)
      z = CLOSED;
    else if (at <= 2)
      z = SEEN;
    else if (item(vref, at, name, -1, &pb) != noErr)
      z = CLOSED;               /* not known what it is */
    else if (vref == users_vref && pb.dirInfo.ioDrParID == users_dir)
      z = CLOSED;               /* another user's */
    else if (r && vref == r->vref && home_dir && pb.dirInfo.ioDrParID == home_dir)
      z = CLOSED;               /* the owner's home */
    else if (r && vref == r->vref && at == r->dir)
      z = UNIX;
    else
      at = pb.dirInfo.ioDrParID;
  }
  __mac_ll_lock(&known_lock);
  known[slot].dir = dir;
  known[slot].vref = vref;
  known[slot].zone = (short)z;
  __mac_ll_unlock(&known_lock);
  return z;
}

static int deny(void) {
  errno = EACCES;
  return -1;
}

int __mac_user_folder(short vref, long dir) {
  return !__mac_session[0] || ID_ROOT(dir) || zone(vref, dir) != CLOSED ? 0 : deny();
}

int __mac_user_runs(short vref, long dir) {
  return !__mac_session[0] || zone(vref, dir) >= UNIX;
}

int __mac_user_is_home(const unsigned char *path) {
  CInfoPBRec pb;
  Str255 name;
  short vref, vol;
  long dir;
  unsigned n = path[0];
  if (!__mac_session[0] || n < 4 || (n > 4 && path[n - 4] != ':') || strncasecmp((const char *)path + n - 3, "Unix", 4) != 0)
    return 0;
  __mac_folder_now(&vref, &dir);
  memcpy(name, path, n + 1);
  vol = __mac_volume_of(path);
  if (item(vref, dir, name, 0, &pb) != noErr || !(pb.dirInfo.ioFlAttrib & 0x10))
    return 0;
  return __mac_home_name(vol ? vol : vref, pb.dirInfo.ioDrParID, (const unsigned char *)"\004Unix") != NULL;
}

/* Whether path is of an item somewhere in the folder whose path is folder and name. */
static int is_in(const unsigned char *path, const unsigned char *folder, const char *name) {
  unsigned n = folder[0], m = (unsigned)strlen(name);
  return n && path[0] > n + m && path[n + m + 1] != ':' && memcmp(path + 1, folder + 1, n) == 0 && memcmp(path + 1 + n, name, m) == 0;
}

/* Whether the path alone says that the item is open to the user. Multiple Users
   makes each call of the File Manager take one to three milliseconds, and most
   paths are of these places. 0: it takes a look. */
static int plainly_open(const unsigned char *path, int write, short vref, long dir) {
  const struct __mac_root *r;
  const unsigned char *colon = memchr(path + 1, ':', path[0]);
  unsigned i;
  for (i = 1; i < path[0]; i++)
    if (path[i] == ':' && path[i + 1] == ':') /* up */
      return 0;
  if (!path[0] || (path[0] == 1 && colon))
    return 0;
  if (!colon || colon == path + 1)
    return !ID_ROOT(dir) && zone(vref, dir) == OPEN;
  if (is_in(path, own_path, ""))
    return 1;
  r = __mac_root();
  return r && ((tmp_dir && is_in(path, r->path, "tmp:")) || (!write && (is_in(path, r->path, "usr:") || is_in(path, r->path, "etc:"))));
}

int __mac_user_item(const unsigned char *path, int write) {
  CInfoPBRec pb;
  Str255 name;
  short vref, vol;
  long dir, in;
  unsigned n;
  int z;
  if (!__mac_session[0])
    return 0;
  __mac_folder_now(&vref, &dir);
  if (plainly_open(path, write, vref, dir))
    return 0;
  memcpy(name, path, path[0] + 1u);
  vol = __mac_volume_of(path);
  if (item(vref, dir, name, 0, &pb) == noErr) {
    in = pb.dirInfo.ioDrParID;
    if (vol)
      vref = vol;
    if ((pb.dirInfo.ioFlAttrib & 0x10) && (pb.dirInfo.ioDrDirID <= 2 ? !write : !write && zone(vref, in) == CLOSED)) {
      /* A disk, or a home itself: it is seen, not what is in it. */
      memcpy(name, path, path[0] + 1u);
      if (pb.dirInfo.ioDrDirID <= 2 ||
          (item(vref, pb.dirInfo.ioDrDirID, name, -1, &pb) == noErr && __mac_home_name(vref, in, name)))
        return 0;
    }
  } else {
    /* There is no such item: the folder that it would be in. */
    n = path[0];
    if (n && path[n] == ':')
      n--;
    while (n && path[n] != ':')
      n--;
    memcpy(name + 1, path + 1, n);
    name[0] = (unsigned char)n;
    if (item(vref, dir, name, n ? 0 : -1, &pb) != noErr)
      return 0;                 /* nor that folder: the call itself says so */
    in = pb.dirInfo.ioDrDirID;
    if (vol)
      vref = vol;
  }
  if (in <= 1)
    z = SEEN;
  else
    z = zone(vref, in);
  return z == OPEN || (z != CLOSED && !write) ? 0 : deny();
}
#endif

/* ---- macspawn.h ---- */

int mac_spawn_user(const char *name) {
#if defined(__powerpc__)
  const struct __mac_root *r = __mac_root();
  if (__mac_session[0]) {
    errno = EPERM;
    return -1;
  }
  if (!name || !*name || (r && strcmp(name, r->owner) == 0)) {
    spawn_as[0] = 0;
    return 0;
  }
  if (!home_of(name, strlen(name), 1)) {
    errno = ENOENT;
    return -1;
  }
  strcpy(spawn_as, name);
  return 0;
#else
  (void)name;
  errno = ENOSYS;
  return -1;
#endif
}

const char *mac_user_account(const char *name) {
#if defined(__powerpc__)
  static char full[32];
  const struct home *a = home_of(name, strlen(name), 1);
  if (a) {
    memcpy(full, a->account + 1, a->account[0]);
    full[a->account[0]] = 0;
    return full;
  }
#else
  (void)name;
#endif
  return NULL;
}

int mac_multiple_users(void) {
#if defined(__powerpc__)
  return __mac_users_on();
#else
  return 0;
#endif
}
