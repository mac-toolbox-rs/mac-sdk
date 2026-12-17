/* malloc's heap in MP mode (mp.h): a boundary-tag allocator with coalescing,
 * shared by the main thread and the MP tasks under one low-level lock, over
 * large chunks of memory that the main thread takes from the Memory Manager.
 *
 * Why not MPAllocateAligned, the allocator Multiprocessing Services offers
 * tasks: measured under Mac OS 9.2.1 (tests/mpprobe), its pool is the
 * application heap and it does not give freed memory back for other sizes:
 * after 31 blocks of 64 KB (all of a 2 MB heap) were allocated and freed, a
 * block of 80,000 bytes could not be had. A program whose block sizes vary
 * soon ran out (the malloc stress test died at once). So MP mode takes
 * chunks of the heap with NewPtr (temporary memory when the heap is full) and
 * manages them here. A chunk is never given back (temporary memory goes back
 * to the system when the program quits).
 *
 * Only the main thread may call NewPtr. A task that needs a new chunk asks
 * the main thread for it (__mac_blue_call) and waits until the main thread
 * next waits itself. The first chunk is taken at start-up, so most programs
 * never need that: a quarter of the largest free block, at most FIRST_MAX; the
 * rest of the heap stays for the Toolbox and MPLibrary (task stacks). Later
 * chunks come from temporary memory when there is some, else from the heap.
 *
 * Blocks: an 8-byte header before the payload, prev_size (the size of the
 * block before, valid when that block is free) and size, whose bit 0 says
 * this block is in use and bit 1 that the one before is. A free block keeps
 * its list links in its payload and its size in the next block's prev_size.
 * Sizes are multiples of 8, at least 16; payloads are 8-byte aligned. Free
 * blocks are in NBINS lists by size class (powers of 2); a search takes the
 * first block that fits in the first non-empty class that can hold it.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#if defined(__powerpc__)
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <MacMemory.h>
#include "macos.h"
#include "mp.h"

#pragma clang diagnostic ignored "-Wuser-defined-warnings"

#define INUSE 1UL
#define PINUSE 2UL
#define FLAGS 3UL
#define HDR 8UL
#define MINBLOCK 16UL
#define NBINS 28
#define FIRST_MAX (1024UL * 1024)
#define GROW_MIN (256UL * 1024)

struct block {
  size_t prev_size;
  size_t head;           /* size | flags */
  struct block *next;    /* free blocks only */
  struct block *prev;
};

static struct block *bins[NBINS];
static volatile long heap_lock;

#define SIZE(b) ((b)->head & ~FLAGS)
#define NEXT(b) ((struct block *)((char *)(b) + SIZE(b)))
#define PAYLOAD(b) ((void *)((char *)(b) + HDR))
#define BLOCK(p) ((struct block *)((char *)(p) - HDR))

static int bin_of(size_t size) {
  int i = 0;
  size >>= 4;
  while (size > 1 && i < NBINS - 1) {
    size >>= 1;
    i++;
  }
  return i;
}

static void unlink_free(struct block *b) {
  if (b->prev)
    b->prev->next = b->next;
  else
    bins[bin_of(SIZE(b))] = b->next;
  if (b->next)
    b->next->prev = b->prev;
}

static void link_free(struct block *b) {
  int i = bin_of(SIZE(b));
  b->prev = NULL;
  b->next = bins[i];
  if (b->next)
    b->next->prev = b;
  bins[i] = b;
}

/* Marks b (size bytes, the flags given) free, with its tag in the next one. */
static void make_free(struct block *b, size_t size, size_t pinuse) {
  struct block *n;
  b->head = size | pinuse;
  n = NEXT(b);
  n->prev_size = size;
  n->head &= ~PINUSE;
  link_free(b);
}

/* Adds a chunk of n bytes at p (8-byte aligned) to the heap. */
static void add_chunk(void *p, size_t n) {
  struct block *b = p, *end;
  n &= ~7UL;
  /* the chunk's last header is an empty block in use, so that no merge
     runs past it */
  end = (struct block *)((char *)p + n - HDR);
  end->head = INUSE;
  b->prev_size = 0;
  make_free(b, n - HDR, PINUSE);
}

/* Takes size bytes (a block size) from a free block, or NULL. */
static struct block *take(size_t size) {
  int i;
  struct block *b;
  for (i = bin_of(size); i < NBINS; i++)
    for (b = bins[i]; b; b = b->next)
      if (SIZE(b) >= size) {
        size_t have = SIZE(b);
        unlink_free(b);
        if (have - size >= MINBLOCK) {
          b->head = size | INUSE | (b->head & PINUSE);
          make_free(NEXT(b), have - size, PINUSE);
        } else {
          b->head |= INUSE;
          NEXT(b)->head |= PINUSE;
        }
        return b;
      }
  return NULL;
}

static void give(struct block *b) {
  size_t size = SIZE(b);
  struct block *n = NEXT(b);
  if (!(n->head & INUSE)) {
    unlink_free(n);
    size += SIZE(n);
  }
  if (!(b->head & PINUSE)) {
    struct block *p = (struct block *)((char *)b - b->prev_size);
    unlink_free(p);
    size += SIZE(p);
    b = p;
  }
  make_free(b, size, b->head & PINUSE);
}

/* A new chunk of at least n bytes, from the main thread. */
struct grow {
  size_t n;
  void *p;
  size_t got;
};

static void grow_on_main(void *arg) {
  struct grow *g = arg;
  size_t n = g->n < GROW_MIN ? GROW_MIN : g->n;
  OSErr err;
  Handle h;
  /* Temporary memory first (free memory outside the partition): the
     partition's own heap is where MPCreateTask takes task stacks, and
     measured under Mac OS 9.2.1 a 2 MB partition with half its heap taken
     had room for only 11 tasks of 64 KB. */
  h = TempNewHandle((Size)n, &err);
  if (h && err == noErr) {
    HLock(h);
    g->p = *h;
    g->got = n;
    return;
  }
  g->p = NewPtr((Size)n);
  if (g->p) {
    g->got = n;
    return;
  }
  /* what the heap still has */
  n = (size_t)MaxBlock();
  if (n >= g->n && (g->p = NewPtr((Size)n)) != NULL)
    g->got = n;
}

/* [0] chunks asked for (by any thread), [1] of them by MP tasks, [2] got. */
volatile long __mac_heap_grows[3];

static void *alloc_block(size_t size) {
  struct block *b;
  struct grow g;
  __mac_ll_lock(&heap_lock);
  b = take(size);
  __mac_ll_unlock(&heap_lock);
  if (b)
    return b;
  g.n = size + 2 * HDR + 8;
  g.p = NULL;
  g.got = 0;
  __mac_heap_grows[0]++;
  if (__mac_mp_on_task())
    __mac_heap_grows[1]++;
  __mac_blue_call(grow_on_main, &g);
  if (!g.p)
    return NULL;
  __mac_heap_grows[2]++;
  __mac_ll_lock(&heap_lock);
  add_chunk((void *)(((uintptr_t)g.p + 7) & ~7UL), g.got - (((uintptr_t)g.p + 7) & 7UL));
  b = take(size);
  __mac_ll_unlock(&heap_lock);
  return b;
}

static size_t block_size(size_t n) {
  size_t s = (n + HDR + 7) & ~7UL;
  return s < MINBLOCK ? MINBLOCK : s;
}

void *__mac_mpheap_alloc(size_t n, size_t align, int clear) {
  struct block *b;
  size_t size;
  if (n > 0x40000000UL || align > 0x10000UL) {
    errno = ENOMEM;
    return NULL;
  }
  if (align <= 8) {
    size = block_size(n);
    b = alloc_block(size);
    if (!b) {
      errno = ENOMEM;
      return NULL;
    }
  } else {
    /* room for a free block of MINBLOCK in front of the aligned payload */
    char *raw;
    uintptr_t at;
    struct block *a;
    size = block_size(n);
    b = alloc_block(size + align + MINBLOCK);
    if (!b) {
      errno = ENOMEM;
      return NULL;
    }
    raw = PAYLOAD(b);
    at = ((uintptr_t)raw + MINBLOCK + align - 1) & ~(uintptr_t)(align - 1);
    a = BLOCK((void *)at);
    __mac_ll_lock(&heap_lock);
    {
      size_t front = (size_t)((char *)a - (char *)b), all = SIZE(b);
      a->head = (all - front) | INUSE;
      b->head = front | INUSE | (b->head & PINUSE);
      give(b); /* the front part is free again; a's PINUSE is cleared */
      /* give back what is left behind a */
      if (SIZE(a) - size >= MINBLOCK) {
        struct block *rest = (struct block *)((char *)a + size);
        rest->head = (SIZE(a) - size) | INUSE | PINUSE;
        a->head = size | INUSE | (a->head & PINUSE);
        give(rest);
      }
    }
    __mac_ll_unlock(&heap_lock);
    b = a;
  }
  if (clear)
    memset(PAYLOAD(b), 0, SIZE(b) - HDR);
  return PAYLOAD(b);
}

void __mac_mpheap_free(void *p) {
  if (!p)
    return;
  __mac_ll_lock(&heap_lock);
  give(BLOCK(p));
  __mac_ll_unlock(&heap_lock);
}

size_t __mac_mpheap_usable(void *p) {
  return p ? SIZE(BLOCK(p)) - HDR : 0;
}

void *__mac_mpheap_realloc(void *old, size_t n) {
  size_t have;
  void *p;
  if (!old)
    return __mac_mpheap_alloc(n, 8, 0);
  have = __mac_mpheap_usable(old);
  if (n <= have)
    return old;
  p = __mac_mpheap_alloc(n, 8, 0);
  if (!p)
    return NULL;
  memcpy(p, old, have);
  __mac_mpheap_free(old);
  return p;
}

/* The first chunk, on the main thread at start-up. Gives 0 when there is no
   memory for one. */
int __mac_mpheap_init(void) {
  size_t n = (size_t)MaxBlock() / 4;
  void *p;
  if (n > FIRST_MAX)
    n = FIRST_MAX;
  if (n < 64 * 1024)
    return 0;
  p = NewPtr((Size)n);
  if (!p)
    return 0;
  add_chunk((void *)(((uintptr_t)p + 7) & ~7UL), n - (((uintptr_t)p + 7) & 7UL));
  return 1;
}
#endif
