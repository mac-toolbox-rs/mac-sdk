/* Segments (macsegment.h): code that is loaded when it is first called.
 *
 * `pef-ld --segment-size KB` cuts the program's code into segments. Each is a
 * fragment of its own, code only, after the program's in the data fork, and
 * the Code Fragment Manager prepares it (GetDiskFragment). With virtual
 * memory on, Mac OS maps the file and the code takes no memory of its own;
 * with virtual memory off it takes temporary memory, outside the partition.
 *
 * Segments use the program's data section and TOC, so r2 is always right and
 * a segment needs no relocation. What changes is where its functions are: each
 * has a slot in the data section, the first word of its descriptor or a word
 * of its own, that calls from other segments go through. While the segment is
 * out, the slot holds the address of a stub in the resident code, which puts
 * the slot's address in r12 and the segment's number in r0 and jumps to
 * __mac_segment_fault. That loads the segment, which writes the real address
 * into its slots, and jumps there. Function pointers are addresses of
 * descriptors and do not change.
 *
 * The linker keeps this file and all that it uses resident, and the whole C
 * library.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#if defined(__powerpc__)
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <CodeFragments.h>
#include <Files.h>
#include <Gestalt.h>
#include <Processes.h>
#include <Timer.h>
#include <macsegment.h>
#include "macos.h"
#include "mp.h"

/* One segment; the linker writes the first three words. */
struct segment {
  unsigned long offset, size;           /* the container in the data fork */
  char *stubs;                          /* the first function's stub */
  char *volatile base;                  /* the code, or NULL when it is out */
  CFragConnectionID conn;
  unsigned long spare;
};

#define MAGIC 0x53454754UL /* 'SEGT' */
#define STUB 16

/* The linker finds this by its name and magic number, and fills it. */
struct {
  unsigned long magic, count;
  struct segment *table;
  char *data;                           /* the program's data section */
} __mac_segment_config = {MAGIC, 0, 0, 0};
#define config __mac_segment_config

/* What a segment starts with. The table has the functions first. */
struct header {
  unsigned long magic, functions, others, table;
};
struct slot {
  unsigned long data, code;
};

static struct __mac_segments_info info;
static FSSpec program;
static int known;                       /* 1: program is set */
static int vectors;                     /* 1: the processor has AltiVec */

extern int __mac_threads_exist(void);   /* thread.c */
extern unsigned long __mac_mp_live(void); /* mp.c */
extern const struct __mac_stack *__mac_main_stack(void);

/* The routine in assembly and what it calls are in one section: the assembler
   knows the entry point of a function (.name) only as a label, and a function
   in a section of its own has none. */
#define TOGETHER __attribute__((section("mac_segment")))

TOGETHER int __mac_segment_vectors(void) {
  return vectors;
}

static void find_program(void) {
  ProcessSerialNumber me = {0, kCurrentProcess};
  ProcessInfoRec p;
  long features;
  memset(&p, 0, sizeof p);
  p.processInfoLength = sizeof p;
  p.processAppSpec = &program;
  known = GetProcessInformation(&me, &p) == noErr;
  vectors = Gestalt('ppcf', &features) == noErr && (features & 1L << 4);
}

static void put(char *text, const char *s) {
  strncat(text, s, 200 - strlen(text));
}

static __attribute__((noreturn)) void failed(unsigned long n, OSErr err) {
  char text[204] = "cannot load segment ", number[12];
  long v[2] = {(long)n, err};
  int i;
  for (i = 0; i < 2; i++) {
    char *p = number + sizeof number - 1;
    unsigned long u = v[i] < 0 ? 0UL - (unsigned long)v[i] : (unsigned long)v[i];
    *p = 0;
    do
      *--p = (char)('0' + u % 10);
    while (u /= 10);
    if (v[i] < 0)
      *--p = '-';
    put(text, i ? " of the program: error " : "");
    put(text, p);
  }
  put(text, err == memFullErr || err == cfragNoPrivateMemErr || err == cfragNoClientMemErr
                ? " (not enough memory)\n" : "\n");
  write(2, text, strlen(text));
  _exit(126);
}

/* Writes the addresses of a segment's functions into their slots, or (base
   NULL) those of their stubs. A slot is one word, so another thread sees the
   old address or the new one, and both work. */
static void set_slots(const struct segment *s, const char *code, int in) {
  const struct header *h = (const struct header *)code;
  const struct slot *t = (const struct slot *)(code + h->table);
  unsigned long i;
  if (in)                               /* the jump tables before the code that uses them */
    for (i = 0; i < h->others; i++)
      *(const char *volatile *)(config.data + t[h->functions + i].data) =
          code + t[h->functions + i].code;
  __asm__ volatile("sync" : : : "memory");
  for (i = 0; i < h->functions; i++)
    *(const char *volatile *)(config.data + t[i].data) = in ? code + t[i].code : s->stubs + STUB * i;
}

/* Loads a segment; on the main thread. */
static void load(void *arg) {
  unsigned long n = *(unsigned long *)arg;
  struct segment *s = &config.table[n];
  UnsignedWide from, to;
  CFragConnectionID conn;
  Ptr code;
  Str255 text;
  OSErr err;
  int again;
  if (s->base)                          /* another thread was first */
    return;
  Microseconds(&from);
  if (!known)
    find_program();
  for (again = 0;; again = 1) {
    code = NULL;
    text[0] = 0;
    err = known ? GetDiskFragment(&program, s->offset, s->size, "\psegment", kPrivateCFragCopy, &conn,
                                  &code, text)
                : fnfErr;
    if (err == noErr || again || !__mac_segments_unload())
      break;
  }
  if (err == noErr && ((const struct header *)code)->magic != MAGIC)
    err = cfragFragmentFormatErr;
  if (err != noErr)
    failed(n, err);
  s->conn = conn;
  set_slots(s, code, 1);
  s->base = code;
  info.loads++;
  info.loaded++;
  info.loaded_bytes += s->size;
  if (info.loaded_bytes > info.peak_bytes)
    info.peak_bytes = info.loaded_bytes;
  Microseconds(&to);
  info.microseconds += to.lo - from.lo;
}

/* The C part of a fault. */
TOGETHER void __mac_segment_load(unsigned long n) {
  int saved = errno;
  __mac_blue_call(load, &n);
  errno = saved;
}

/* A stub comes here: r12 is the address of the slot, r0 the segment's number,
   and all else is as the caller of the function left it. Everything that can
   hold an argument is kept: r3 to r10, r11, f1 to f13, and v2 to v13 when the
   processor has them. The frame has the caller's return address in its place,
   so the caller's segment is seen to be in use. */
TOGETHER __attribute__((naked)) void __mac_segment_fault(void) {
  __asm__(
      "stw 11, -4(1)\n\t"
      "mflr 11\n\t"
      "stw 11, 8(1)\n\t"
      "stwu 1, -448(1)\n\t"
      "stw 3, 64(1)\n\tstw 4, 68(1)\n\tstw 5, 72(1)\n\tstw 6, 76(1)\n\t"
      "stw 7, 80(1)\n\tstw 8, 84(1)\n\tstw 9, 88(1)\n\tstw 10, 92(1)\n\t"
      "stw 12, 96(1)\n\tstw 0, 100(1)\n\t"
      "stfd 1, 112(1)\n\tstfd 2, 120(1)\n\tstfd 3, 128(1)\n\tstfd 4, 136(1)\n\t"
      "stfd 5, 144(1)\n\tstfd 6, 152(1)\n\tstfd 7, 160(1)\n\tstfd 8, 168(1)\n\t"
      "stfd 9, 176(1)\n\tstfd 10, 184(1)\n\tstfd 11, 192(1)\n\tstfd 12, 200(1)\n\t"
      "stfd 13, 208(1)\n\t"
      "bl .__mac_segment_vectors\n\tnop\n\t"
      "stw 3, 104(1)\n\t"
      "cmpwi 3, 0\n\tbeq 1f\n\t"
      "addi 11, 1, 239\n\trlwinm 11, 11, 0, 0, 27\n\t"
      /* stvx 2..13, 0, 9 as words: the C library is built for every processor */
      "addi 9, 11, 0\n\t.long 0x7c4049ce\n\t"
      "addi 9, 11, 16\n\t.long 0x7c6049ce\n\t"
      "addi 9, 11, 32\n\t.long 0x7c8049ce\n\t"
      "addi 9, 11, 48\n\t.long 0x7ca049ce\n\t"
      "addi 9, 11, 64\n\t.long 0x7cc049ce\n\t"
      "addi 9, 11, 80\n\t.long 0x7ce049ce\n\t"
      "addi 9, 11, 96\n\t.long 0x7d0049ce\n\t"
      "addi 9, 11, 112\n\t.long 0x7d2049ce\n\t"
      "addi 9, 11, 128\n\t.long 0x7d4049ce\n\t"
      "addi 9, 11, 144\n\t.long 0x7d6049ce\n\t"
      "addi 9, 11, 160\n\t.long 0x7d8049ce\n\t"
      "addi 9, 11, 176\n\t.long 0x7da049ce\n\t"
      "1:\n\t"
      "lwz 3, 100(1)\n\t"
      "bl .__mac_segment_load\n\tnop\n\t"
      "lwz 3, 104(1)\n\tcmpwi 3, 0\n\tbeq 2f\n\t"
      "addi 11, 1, 239\n\trlwinm 11, 11, 0, 0, 27\n\t"
      /* lvx 2..13, 0, 9 */
      "addi 9, 11, 0\n\t.long 0x7c4048ce\n\t"
      "addi 9, 11, 16\n\t.long 0x7c6048ce\n\t"
      "addi 9, 11, 32\n\t.long 0x7c8048ce\n\t"
      "addi 9, 11, 48\n\t.long 0x7ca048ce\n\t"
      "addi 9, 11, 64\n\t.long 0x7cc048ce\n\t"
      "addi 9, 11, 80\n\t.long 0x7ce048ce\n\t"
      "addi 9, 11, 96\n\t.long 0x7d0048ce\n\t"
      "addi 9, 11, 112\n\t.long 0x7d2048ce\n\t"
      "addi 9, 11, 128\n\t.long 0x7d4048ce\n\t"
      "addi 9, 11, 144\n\t.long 0x7d6048ce\n\t"
      "addi 9, 11, 160\n\t.long 0x7d8048ce\n\t"
      "addi 9, 11, 176\n\t.long 0x7da048ce\n\t"
      "2:\n\t"
      "lwz 11, 456(1)\n\tmtlr 11\n\t"
      "lwz 12, 96(1)\n\tlwz 12, 0(12)\n\tmtctr 12\n\t"
      "lwz 3, 64(1)\n\tlwz 4, 68(1)\n\tlwz 5, 72(1)\n\tlwz 6, 76(1)\n\t"
      "lwz 7, 80(1)\n\tlwz 8, 84(1)\n\tlwz 9, 88(1)\n\tlwz 10, 92(1)\n\t"
      "lfd 1, 112(1)\n\tlfd 2, 120(1)\n\tlfd 3, 128(1)\n\tlfd 4, 136(1)\n\t"
      "lfd 5, 144(1)\n\tlfd 6, 152(1)\n\tlfd 7, 160(1)\n\tlfd 8, 168(1)\n\t"
      "lfd 9, 176(1)\n\tlfd 10, 184(1)\n\tlfd 11, 192(1)\n\tlfd 12, 200(1)\n\t"
      "lfd 13, 208(1)\n\t"
      "lwz 11, 444(1)\n\t"
      "addi 1, 1, 448\n\t"
      "bctr\n\t");
}

int __mac_segment_preload(unsigned long n) {
  if (n >= config.count)
    return -1;
  __mac_segment_load(n);
  return 0;
}

unsigned long __mac_segments_unload(void) {
  const struct __mac_stack *stack = __mac_main_stack();
  char *sp = __builtin_frame_address(0);
  unsigned long i, bytes = 0;
  if (!info.loaded || __mac_mp_on_task() || __mac_mp_live() || __mac_threads_exist() || !stack ||
      sp < stack->lo || sp >= stack->hi)
    return 0;
  for (i = 0; i < config.count; i++) {
    struct segment *s = &config.table[i];
    char *base = s->base;
    char *const *p;
    if (!base)
      continue;
    /* A word on the stack that points into the segment may be a return
       address. */
    for (p = (char *const *)((unsigned long)sp & ~3UL); (char *)p + 4 <= stack->hi; p++)
      if (*p >= base && *p < base + s->size)
        break;
    if ((char *)p + 4 <= stack->hi)
      continue;
    set_slots(s, base, 0);
    s->base = NULL;
    CloseConnection(&s->conn);
    info.unloads++;
    info.loaded--;
    info.loaded_bytes -= s->size;
    bytes += s->size;
  }
  return bytes;
}

void __mac_segments_get_info(struct __mac_segments_info *out) {
  unsigned long i;
  *out = info;
  out->count = config.count;
  out->bytes = 0;
  for (i = 0; i < config.count; i++)
    out->bytes += config.table[i].size;
}
#endif
