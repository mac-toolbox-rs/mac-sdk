/* malloc and friends over the Memory Manager: each block is a
 * nonrelocatable block (NewPtr) in the application heap, so memory comes
 * from the program's partition (its SIZE resource) and goes back to it
 * when freed. aligned_alloc, posix_memalign and memalign take a larger
 * block when NewPtr's is not aligned enough, and remember it in a list
 * that free and realloc look in first.
 *
 * When the heap has no room for a block of TEMP_MIN bytes or more,
 * malloc takes it from temporary memory (TempNewHandle, locked), which
 * is the free memory outside all partitions. Thus a program with a small
 * partition can still get a large buffer, such as a picture of the whole
 * screen. The Process Manager frees temporary memory when the program
 * quits. Such blocks are also in a list.
 *
 * Alignment: a block is as aligned as NewPtr makes it. Measured with 510
 * blocks of mixed sizes: on a Mac Plus (System 3.0 and 6.0.8) and a Mac 512K
 * (System 2.0) a block is only 2-byte aligned (about half of the blocks are
 * not a multiple of 4); on a Quadra 800 (Mac OS 7.6.1) and under Mac OS 9.2.1
 * every block is 16-byte aligned, for 68k programs and for PowerPC ones
 * (PowerPC before Mac OS 9 was not measured). The 2 of the 68k is enough for
 * every type of the 68k ABI, whose alignments are all 2 (_Alignof of long,
 * double and pointers is 2), but not for max_align_t, which clang gives 8.
 * Ask aligned_alloc, posix_memalign or memalign for more. On PowerPC malloc
 * guarantees MALLOC_ALIGN (8, for double and long long, and what Rust's std
 * relies on): a block from NewPtr or temporary memory that is less aligned
 * (none was under Mac OS 9.2.1; earlier Memory Managers are not measured) is
 * given back and replaced by an aligned one.
 *
 * Cost, measured with 4000 blocks: the Memory Manager adds 8 bytes to a
 * block on a Plus (System 3.0; at least 12 bytes a block), 12 to 24 on
 * System 7.6.1 and 16 to 31 under Mac OS 9.2.1 (16-byte granules). On the
 * Plus NewPtr walks the heap, so each malloc costs time in proportion to the
 * blocks alive: 3.7 ms with 250 blocks, 72 ms with 2000 to 4000 (a churn of
 * 4000 mixed operations took 65 s there, 0.26 s on the Quadra 800 and 0.04 s
 * for PowerPC under Mac OS 9.2.1, where malloc stays at 3 to 6 us).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <Gestalt.h>
#include <Memory.h>
#include <macstack.h>
#include "macos.h"
#include "mp.h"

#if defined(__powerpc__)
/* In MP mode (mp.h) every block comes from mpheap.c, a heap that the main
   thread and the MP tasks share under a lock (a task may not call the Memory
   Manager), on the main thread as on the tasks. The mode is fixed before the
   first malloc, so no block ever crosses allocators. */
void *__mac_mpheap_alloc(size_t n, size_t align, int clear);
void __mac_mpheap_free(void *p);
void *__mac_mpheap_realloc(void *old, size_t n);
size_t __mac_mpheap_usable(void *p);
#define MP_ALLOC(n, align, clear) \
  do { \
    if (__mac_mp) { \
      __mac_stack_check(); \
      return __mac_mpheap_alloc((n), (align), (clear)); \
    } \
  } while (0)
#else
#define MP_ALLOC(n, align, clear) do { } while (0)
#endif

/* The smallest block that can come from temporary memory. */
#define TEMP_MIN 65536L
/* The bits of gestaltOSAttr: the temporary memory calls, real temporary
   memory, and temporary memory that is freed when the program quits. */
#define TEMP_BITS ((1L << 4) | (1L << 5) | (1L << 6))

/* Just before each such aligned pointer: the next one, and the NewPtr
   block it is in. */
struct aligned {
  struct aligned *next;
  Ptr block;
};
static struct aligned *aligned_blocks;

/* The entry for p if it is one of those, taken out of the list. */
static struct aligned *take_aligned(void *p) {
  struct aligned **l;
  for (l = &aligned_blocks; *l; l = &(*l)->next)
    if ((void *)(*l + 1) == p) {
      struct aligned *a = *l;
      *l = a->next;
      return a;
    }
  return NULL;
}

/* Just before each block from temporary memory: the next one, its
   handle, and its size. */
struct temp {
  struct temp *next;
  Handle handle;
  size_t size;
  long pad; /* makes the header 16 bytes */
};
static struct temp *temp_blocks;

/* The entry for p if it is a block from temporary memory, or NULL. */
static struct temp *find_temp(void *p) {
  struct temp *t;
  for (t = temp_blocks; t; t = t->next)
    if ((void *)(t + 1) == p)
      return t;
  return NULL;
}

/* Tells if the system has temporary memory that it frees when the
   program quits (System 7). */
static int have_temp(void) {
  static int state; /* 0 not known, 1 yes, -1 no */
  long attr;
  if (!state)
    state = __mac_gestalt(gestaltOSAttr, &attr) == noErr && (attr & TEMP_BITS) == TEMP_BITS ? 1 : -1;
  return state > 0;
}

/* Gives a block of n bytes from temporary memory, or NULL. */
static void *temp_alloc(size_t n) {
  OSErr err;
  Handle h;
  struct temp *t;
  if (n < TEMP_MIN || n > (size_t)0x7FFFFFFF - sizeof *t || !have_temp())
    return NULL;
  h = TempNewHandle((Size)(n + sizeof *t), &err);
  if (!h || err != noErr)
    return NULL;
  HLock(h);
  t = (struct temp *)*h;
  t->handle = h;
  t->size = n;
  t->next = temp_blocks;
  temp_blocks = t;
  return t + 1;
}

/* Releases a block from temporary memory if p is one; tells if it was. */
static int temp_free(void *p) {
  struct temp **l;
  for (l = &temp_blocks; *l; l = &(*l)->next)
    if ((void *)(*l + 1) == p) {
      Handle h = (*l)->handle;
      *l = (*l)->next;
      DisposeHandle(h);
      return 1;
    }
  return 0;
}

/* The alignment malloc guarantees. */
#if TARGET_CPU_PPC
#define MALLOC_ALIGN 8
#else
#define MALLOC_ALIGN 2
#endif

static void *aligned_new(size_t align, size_t n);

/* Gives a block of n bytes, or NULL with ENOMEM. */
void *malloc(size_t n) {
  void *p;
  MP_ALLOC(n, 8, 0);
  __mac_stack_check();
  p = NewPtr((Size)n);
  if (!p)
    p = temp_alloc(n);
  if (p && ((uintptr_t)p & (MALLOC_ALIGN - 1))) {
    if (!(temp_blocks && temp_free(p)))
      DisposePtr((Ptr)p);
    p = aligned_new(MALLOC_ALIGN, n);
  }
  if (!p)
    errno = ENOMEM;
  return p;
}

/* Releases a block from malloc and friends. */
void free(void *p) {
  struct aligned *a;
  if (!p)
    return;
#if defined(__powerpc__)
  if (__mac_mp) {
    __mac_mpheap_free(p);
    return;
  }
#endif
  if (temp_blocks && temp_free(p))
    return;
  a = aligned_blocks ? take_aligned(p) : NULL;
  DisposePtr(a ? a->block : (Ptr)p);
}

/* Gives a zeroed block for count objects of size bytes. */
void *calloc(size_t count, size_t size) {
  Ptr p;
  __mac_stack_check();
  if (size && count > (size_t)0x7FFFFFFF / size) {
    errno = ENOMEM;
    return NULL;
  }
  MP_ALLOC(count * size, 8, 1);
  p = NewPtrClear((Size)(count * size));
  if (p && ((uintptr_t)p & (MALLOC_ALIGN - 1))) {
    DisposePtr(p);
    p = NULL;
  }
  if (!p && (p = malloc(count * size)) != NULL)
    memset(p, 0, count * size);
  if (!p)
    errno = ENOMEM;
  return p;
}

/* Changes the size of a block; it can move. */
void *realloc(void *old, size_t n) {
  Ptr p;
  Size have;
  struct aligned *a;
  struct temp *t;
#if defined(__powerpc__)
  if (__mac_mp) {
    __mac_stack_check();
    return __mac_mpheap_realloc(old, n);
  }
#endif
  if (!old)
    return malloc(n);
  __mac_stack_check();
  if (temp_blocks && (t = find_temp(old)) != NULL) {
    /* A block of temporary memory moves to a new block. */
    void *q;
    if (n <= t->size)
      return old;
    q = malloc(n);
    if (!q)
      return NULL;
    memcpy(q, old, t->size);
    free(old);
    return q;
  }
  if (aligned_blocks && (a = take_aligned(old))) {
    /* Not in place: the block must stay aligned. */
    have = GetPtrSize(a->block) - ((char *)old - (char *)a->block);
    p = malloc(n);
    if (!p) {
      a->next = aligned_blocks;   /* old stays valid */
      aligned_blocks = a;
      errno = ENOMEM;
      return NULL;
    }
    memcpy(p, old, have < (Size)n ? (size_t)have : n);
    DisposePtr(a->block);
    return p;
  }
  /* Grow or shrink in place when the heap allows it. */
  SetPtrSize((Ptr)old, (Size)n);
  if (MemError() == noErr)
    return old;
  p = malloc(n);
  if (!p)
    return NULL;
  have = GetPtrSize((Ptr)old);
  memcpy(p, old, have < (Size)n ? (size_t)have : n);
  DisposePtr((Ptr)old);
  return p;
}

/* Gives a block of n bytes at a multiple of align (a power of 2). */
void *aligned_alloc(size_t align, size_t n) {
  Ptr p;
  if (!align || (align & (align - 1))) {
    errno = EINVAL;
    return NULL;
  }
#if defined(__powerpc__)
  MP_ALLOC(n, align, 0);
#endif
  p = malloc(n);
  if (!p || !((uintptr_t)p & (align - 1)))
    return p;
  free(p); /* not DisposePtr: it may be a block of temporary memory */
  return aligned_new(align, n);
}

/* Gives a block of n bytes at a multiple of align inside a larger NewPtr
   block, and remembers it in the list. */
static void *aligned_new(size_t align, size_t n) {
  Ptr p;
  char *q;
  struct aligned *a;
  if (n > (size_t)0x7FFFFFFF - align - sizeof *a) {
    errno = ENOMEM;
    return NULL;
  }
  p = NewPtr((Size)(n + align + sizeof *a));
  if (!p) {
    errno = ENOMEM;
    return NULL;
  }
  q = (char *)(((uintptr_t)p + sizeof *a + align - 1) & ~(uintptr_t)(align - 1));
  a = (struct aligned *)q - 1;
  a->block = p;
  a->next = aligned_blocks;
  aligned_blocks = a;
  return q;
}

/* The same as aligned_alloc. */
void *memalign(size_t align, size_t n) {
  return aligned_alloc(align, n);
}

/* Puts an aligned block in *out; gives 0 or an error number. */
int posix_memalign(void **out, size_t align, size_t n) {
  void *p;
  int saved = errno;
  if (align % sizeof(void *) || (align & (align - 1)))
    return EINVAL;
  p = aligned_alloc(align, n);
  if (!p) {
    errno = saved;
    return ENOMEM;
  }
  *out = p;
  return 0;
}

/* Gives the number of bytes that the block p can hold. */
size_t malloc_usable_size(void *p) {
  struct aligned *a;
  struct temp *t;
  if (!p)
    return 0;
#if defined(__powerpc__)
  if (__mac_mp)
    return __mac_mpheap_usable(p);
#endif
  if (temp_blocks && (t = find_temp(p)) != NULL)
    return t->size;
  for (a = aligned_blocks; a; a = a->next)
    if ((void *)(a + 1) == p)
      return (size_t)(GetPtrSize(a->block) - ((char *)p - (char *)a->block));
  return (size_t)GetPtrSize((Ptr)p);
}
