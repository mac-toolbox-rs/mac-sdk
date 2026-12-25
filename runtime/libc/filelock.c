/* The locks of files (PowerPC): what flock and fcntl's F_SETLK, F_SETLKW and
 * F_GETLK (fd.c) ask for. cargo and rustc need them: rustc makes no
 * incremental build without a lock on its folder.
 *
 * Mac OS locks a range of a file only when the file is shared over a network,
 * and has no locks that a program asks about. So the locks are the
 * library's: a table in the system heap (as sh_table, proc.h) with the file
 * (its volume and number), the range and the holder. They are for programs
 * that ask, as on Unix: a read or a write does not look at them.
 *
 * As on Unix, a flock belongs to the open file (the copies that dup and
 * posix_spawn make of the descriptor hold it too) and goes when the last
 * descriptor is closed; an fcntl lock belongs to the program, and goes when
 * the program closes any descriptor of the file. The two do not see each
 * other. A program that ended without the library's exit holds nothing: its
 * locks are taken away when they stop another one.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <string.h>
#include <MacMemory.h>
#include <Processes.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

#define SH_LOCK_SELECTOR SH_SEL('cRpl', 'cR6l')
#define SH_LOCK_MAGIC 0x63526C31UL /* 'cRl1' */
enum { SH_LOCKS = 256 };

#if defined(__m68k__)
#pragma pack(push, 2)          /* as in proc.h */
#endif
struct sh_lock {
  unsigned long pid;            /* the program that asked; 0: free */
  unsigned long pid_high;
  void *owner;                  /* flock: the open file; NULL: the program */
  long shared;                  /* the open file is a struct sh_file */
  struct __mac_file_id file;
  long excl;
  long start, end;              /* the first and the last byte */
};
struct sh_locks {
  unsigned long magic;
  volatile long lk;
  struct sh_lock l[SH_LOCKS];
};

#if defined(__m68k__)
#pragma pack(pop)
#endif

int __mac_locks_used;

static struct sh_locks *locks;
static unsigned long my_high;

/* On the main thread: finds the table, and makes it when *arg is set. */
static void find(void *arg) {
  long v;
  struct sh_locks *t;
  ProcessSerialNumber me;
  if (locks)
    return;
  if (GetCurrentProcess(&me) == noErr)
    my_high = me.highLongOfPSN;
  if (__mac_gestalt(SH_LOCK_SELECTOR, &v) == noErr && v) {
    if (((struct sh_locks *)v)->magic == SH_LOCK_MAGIC)
      locks = (struct sh_locks *)v;
    return;
  }
  if (!*(int *)arg || !(t = (struct sh_locks *)NewPtrSysClear(sizeof *t)))
    return;
  t->magic = SH_LOCK_MAGIC;
  if (__mac_gestalt_new(SH_LOCK_SELECTOR, (long)t) != noErr)
    DisposePtr((Ptr)t);
  else
    locks = t;
}

static struct sh_locks *table(int make) {
  if (!locks) {
    if (__mac_mp_on_task())
      __mac_blue_call(find, &make);
    else
      find(&make);
  }
  return locks;
}

static void LOCK(void) {
  __mac_sh_enter();
  __mac_ll_lock(&locks->lk);
}
static void UNLOCK(void) {
  __mac_ll_unlock(&locks->lk);
  __mac_sh_leave();
}

struct holder {
  unsigned long pid, high;
  int gone;
};
static void ask_gone(void *arg) {
  struct holder *h = arg;
  h->gone = __mac_sh_gone(h->high, h->pid);
}

/* Is l held by owner (NULL: this program)? */
static int mine(const struct sh_lock *l, void *owner) {
  return owner ? l->owner == owner : !l->owner && l->pid == __mac_pid;
}

static int same(const struct sh_lock *l, const struct __mac_file_id *f) {
  return l->pid && l->file.vref == f->vref && l->file.num == f->num;
}

/* The first lock that stops owner's request (the table locked), or NULL. */
static struct sh_lock *conflict(const struct __mac_file_id *f, void *owner, int excl, long start, long end) {
  int i;
  for (i = 0; i < SH_LOCKS; i++) {
    struct sh_lock *l = &locks->l[i];
    if (same(l, f) && !l->owner == !owner && !mine(l, owner) && (excl || l->excl) &&
        l->start <= end && l->end >= start)
      return l;
  }
  return NULL;
}

static struct sh_lock *free_lock(void) {
  int i;
  for (i = 0; i < SH_LOCKS; i++)
    if (!locks->l[i].pid)
      return &locks->l[i];
  return NULL;
}

/* Takes owner's locks out of the range; what is left of them stays. The table
   is locked, and has a free entry (a lock may become two). */
static int clear_range(const struct __mac_file_id *f, void *owner, long start, long end) {
  int i, some = 0;
  for (i = 0; i < SH_LOCKS; i++) {
    struct sh_lock *l = &locks->l[i];
    if (!same(l, f) || !mine(l, owner) || l->start > end || l->end < start)
      continue;
    some = 1;
    if (l->start < start && l->end > end) {
      struct sh_lock *m = free_lock();
      if (m) {
        *m = *l;
        m->start = end + 1;
      }
      l->end = start - 1;
      break;                    /* no other lock of owner's is in the range */
    } else if (l->start < start) {
      l->end = start - 1;
    } else if (l->end > end) {
      l->start = end + 1;
    } else {
      l->pid = 0;
    }
  }
  return some;
}

int __mac_lock(const struct __mac_file_id *f, void *owner, int shared, int kind, long start, long end,
               struct __mac_lock_info *who) {
  struct sh_lock *l;
  int some;
  if (!table(kind != 0))
    return kind ? ENOLCK : 0;
  for (;;) {
    struct holder h;
    int i, frees = 0;
    LOCK();
    l = kind ? conflict(f, owner, kind == 2, start, end) : NULL;
    if (!l)
      break;
    if (who) {
      who->pid = l->pid;
      who->excl = (int)l->excl;
      who->start = l->start;
      who->end = l->end;
    }
    h.pid = l->pid;
    h.high = l->pid_high;
    h.gone = 0;
    /* a flock of an open file that other programs have too outlives the one
       that asked for it */
    if (h.pid == __mac_pid || (l->shared && ((struct sh_file *)l->owner)->refs > 0)) {
      UNLOCK();
      return EAGAIN;
    }
    UNLOCK();
    if (__mac_mp_on_task())
      __mac_blue_call(ask_gone, &h);
    else
      ask_gone(&h);
    if (!h.gone)
      return EAGAIN;
    LOCK();
    for (i = 0; i < SH_LOCKS; i++) {
      l = &locks->l[i];
      if (l->pid == h.pid && l->pid_high == h.high &&
          !(l->shared && ((struct sh_file *)l->owner)->refs > 0)) {
        l->pid = 0;
        frees++;
      }
    }
    UNLOCK();
    if (!frees)
      return EAGAIN;
  }
  if (who) {                    /* only a question */
    who->pid = 0;
    UNLOCK();
    return 0;
  }
  l = free_lock();
  if (!l && kind) {
    UNLOCK();
    return ENOLCK;
  }
  some = clear_range(f, owner, start, end);
  if (kind && (l = free_lock()) != NULL) {
    l->pid_high = my_high;
    l->owner = owner;
    l->shared = shared;
    l->file = *f;
    l->excl = kind == 2;
    l->start = start;
    l->end = end;
    l->pid = __mac_pid;
    __mac_locks_used = 1;
  }
  UNLOCK();
  if (some)
    __mac_changed();            /* somebody may wait for what was let go */
  return kind && !l ? ENOLCK : 0;
}

/* Lets go of the locks that match: of owner, or (NULL) of this program on f,
   or (both NULL) of this program. */
static void drop(void *owner, const struct __mac_file_id *f) {
  int i, some = 0;
  if (!table(0))
    return;
  LOCK();
  for (i = 0; i < SH_LOCKS; i++) {
    struct sh_lock *l = &locks->l[i];
    if (!l->pid)
      continue;
    if (owner ? l->owner == owner
              : l->pid == __mac_pid && (f ? !l->owner && same(l, f)
                                          : !(l->shared && ((struct sh_file *)l->owner)->refs > 0))) {
      l->pid = 0;
      some = 1;
    }
  }
  UNLOCK();
  if (some)
    __mac_changed();
}

void __mac_lock_drop(void *owner) {
  drop(owner, NULL);
}

void __mac_lock_closed(const struct __mac_file_id *f) {
  drop(NULL, f);
}

void __mac_lock_exit(void) {
  if (__mac_locks_used)
    drop(NULL, NULL);
}

void __mac_lock_moved(void *from, struct sh_file *to) {
  int i;
  if (!__mac_locks_used || !table(0))
    return;
  LOCK();
  for (i = 0; i < SH_LOCKS; i++)
    if (locks->l[i].pid == __mac_pid && locks->l[i].owner == from) {
      locks->l[i].owner = to;
      locks->l[i].shared = 1;
    }
  UNLOCK();
}
