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
#include <fcntl.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <CodeFragments.h>
#include <Files.h>
#include <Gestalt.h>
#include <MacMemory.h>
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
  volatile unsigned long live;          /* 0: its slots are stubs again (age) */
};

#define MAGIC 0x53454754UL /* 'SEGT' */
#define STUB 16

/* The linker finds this by its name and magic number, and fills it. */
struct {
  unsigned long magic, count;           /* TRACED | the number of segments */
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

#define TRACED 0x80000000UL             /* linked with --segment-trace */
#define COUNT (config.count & ~TRACED)

/* --segment-trace: every call into a segment goes through a slot, and a slot
   gets the real address only when its own function is called. So each function
   is seen once, at its first call: trace has its segment and its place in the
   code, in the order of the calls (the code itself may be freed later). */
#define TRACE_MAX 262144UL
static struct called {
  unsigned long segment, code;
} *trace;
static unsigned long traced;            /* how many; more than TRACE_MAX are not kept */

/* Memory comes back in two steps. To age a segment points its slots at the
   stubs again and leaves its code in memory: always safe, and the next call
   only sets the slots. A segment that is still aged when memory is short has
   not been called since, and goes first. */
#define AGE_BYTES (4UL * 1024 * 1024)   /* loads between two agings */
#define RESERVE (3UL * 1024 * 1024)     /* temporary memory that loading leaves */

/* A read of the disk takes about as long for 1 MB as for one segment, and the
   segments that a run needs are next to each other (--segment-order). So while
   there is much free memory, a load reads its neighbours too. They wait in
   blocks of their own, not prepared: no code runs in them and no slot leads to
   them, so they can be thrown away at any time, and are first when memory is
   short. With virtual memory the Code Fragment Manager maps the file instead,
   which takes no temporary memory, so nothing is read ahead. */
#define AHEAD (1024UL * 1024)           /* bytes in one read */
#define AHEAD_FREE (48UL * 1024 * 1024) /* free temporary memory that it leaves */
static Handle *blocks;                  /* a segment's container, or NULL; NULL: the file is mapped */
static unsigned long since_aging;
static struct __mac_segments_info info;

static unsigned long reclaim(unsigned long n);
static void age(void);
static FSSpec program;
static int known;                       /* 1: program is set */
static int vectors;                     /* 1: the processor has AltiVec */

extern int __mac_threads_exist(void);   /* thread.c */
extern int __mac_mp_stop_world(void);   /* mp.c, the next two too */
extern void __mac_mp_start_world(void);
extern int __mac_mp_stopped_stack(int i, char **lo, char **hi);
extern unsigned long (*__mac_memory_reclaim)(unsigned long n); /* pool.c */
extern void (*__mac_memory_unread)(void);                       /* the same */
extern const struct __mac_stack *__mac_main_stack(void);

/* The routine in assembly and what it calls are in one section: the assembler
   knows the entry point of a function (.name) only as a label, and a function
   in a section of its own has none. */
#define TOGETHER __attribute__((section("mac_segment")))

TOGETHER int __mac_segment_vectors(void) {
  return vectors;
}

/* The program's file has the name and the folder that it has now, also when
   somebody renamed or moved it since the program started: from the file that
   the Process Manager keeps open for its resources. */
static int find_again(void) {
  struct __mac_shared_segments at;
  short file;
  long n = sizeof at;
  FCBPBRec b;
  Str63 name;
  memset(&b, 0, sizeof b);
  b.ioNamePtr = name;
  b.ioRefNum = LMGetCurApRefNum();
  if (PBGetFCBInfoSync(&b) != noErr)
    return 0;
  program.vRefNum = b.ioFCBVRefNum;
  program.parID = b.ioFCBParID;
  memcpy(program.name, name, name[0] + 1);
  /* A copy that posix_spawn made has no segments, but says where they are. */
  if (FSpOpenDF(&program, fsRdPerm, &file) == noErr) {
    if (SetFPos(file, fsFromLEOF, -n) == noErr && FSRead(file, &n, &at) == noErr && at.magic == 'SEGF') {
      if (at.size)                      /* beside it: the volume's number may be another by now */
        at.original.vRefNum = program.vRefNum;
      program = at.original;
    }
    FSClose(file);
  }
  return known = 1;
}

static void find_program(void) {
  ProcessSerialNumber me = {0, kCurrentProcess};
  ProcessInfoRec p;
  long features;
  memset(&p, 0, sizeof p);
  p.processInfoLength = sizeof p;
  p.processAppSpec = &program;
  known = GetProcessInformation(&me, &p) == noErr;
  find_again();
  vectors = Gestalt('ppcf', &features) == noErr && (features & 1L << 4);
  if (Gestalt(gestaltVMAttr, &features) != noErr || !(features & 1L << gestaltVMPresent))
    blocks = (Handle *)NewPtrClear((Size)(COUNT * sizeof *blocks));
}

/* Reads n bytes of the program's file. It is not kept open, since nothing
   closes it for a program that ends in an unusual way. */
static OSErr read_program(unsigned long at, unsigned long n, Ptr to) {
  ParamBlockRec pb;
  short file;
  OSErr err = FSpOpenDF(&program, fsRdPerm, &file);
  if (err != noErr)
    return err;
  memset(&pb, 0, sizeof pb);
  pb.ioParam.ioRefNum = file;
  pb.ioParam.ioBuffer = to;
  pb.ioParam.ioReqCount = (long)n;
  pb.ioParam.ioPosMode = fsFromStart;
  pb.ioParam.ioPosOffset = (long)at;
  err = PBReadSync(&pb);
  FSClose(file);
  info.reads++;
  return err;
}

/* A locked block of temporary memory. */
static Handle block(unsigned long n) {
  OSErr err;
  Handle h = TempNewHandle((Size)n, &err);
  if (h)
    HLock(h);
  return h;
}

/* Reads the segments around segment n in one piece, as far as they are not in
   memory yet. Best effort: what fails is read alone when it is called. */
static void read_ahead(unsigned long n) {
  struct segment *t = config.table;
  unsigned long first = n, last = n, i, bytes = t[n].size;
  Handle all;
  /* first those after it, then those before it */
  while (last + 1 < COUNT && !t[last + 1].base && !blocks[last + 1] &&
         t[last + 1].offset >= t[last].offset + t[last].size &&
         t[last + 1].offset + t[last + 1].size - t[first].offset <= AHEAD)
    last++;
  while (first && !t[first - 1].base && !blocks[first - 1] &&
         t[first - 1].offset + t[first - 1].size <= t[first].offset &&
         t[last].offset + t[last].size - t[first - 1].offset <= AHEAD)
    first--;
  bytes = t[last].offset + t[last].size - t[first].offset;
  if (first == last || (unsigned long)TempFreeMem() < 2 * bytes + AHEAD_FREE || !(all = block(bytes)))
    return;
  if (read_program(t[first].offset, bytes, *all) == noErr)
    for (i = first; i <= last && (blocks[i] = block(t[i].size)) != NULL; i++) {
      BlockMoveData(*all + (t[i].offset - t[first].offset), *blocks[i], (Size)t[i].size);
      info.waiting_bytes += t[i].size;
    }
  DisposeHandle(all);
}

/* Throws away what waits, all of it or until a block of want bytes fits. */
static unsigned long drop_waiting(unsigned long want) {
  unsigned long i, bytes = 0;
  Size grow;
  for (i = COUNT; blocks && info.waiting_bytes && i-- > 0;)
    if (blocks[i] && !config.table[i].base) {
      DisposeHandle(blocks[i]);
      blocks[i] = NULL;
      bytes += config.table[i].size;
      info.waiting_bytes -= config.table[i].size;
      if (want && bytes >= want && (unsigned long)TempMaxMem(&grow) >= want)
        break;
    }
  return bytes;
}

/* Has the Code Fragment Manager prepare a segment. */
static OSErr prepare(unsigned long n, CFragConnectionID *conn, Ptr *code, StringPtr text) {
  struct segment *s = &config.table[n];
  OSErr err;
  if (!blocks)
    return GetDiskFragment(&program, s->offset, s->size, "\psegment", kPrivateCFragCopy, conn, code, text);
  if (!blocks[n])
    read_ahead(n);
  if (!blocks[n]) {
    if (!(blocks[n] = block(s->size)))
      return cfragNoPrivateMemErr;
    info.waiting_bytes += s->size;
    err = read_program(s->offset, s->size, *blocks[n]);
    if (err != noErr)
      goto failed;
  }
  MakeDataExecutable(*blocks[n], s->size); /* the code runs where it is */
  err = GetMemFragment(*blocks[n], (long)s->size, "\psegment", kPrivateCFragCopy, conn, code, text);
failed:
  info.waiting_bytes -= s->size;
  if (err != noErr) {
    DisposeHandle(blocks[n]);
    blocks[n] = NULL;
  }
  return err;
}

static void put(char *text, const char *s) {
  strncat(text, s, 200 - strlen(text));
}

/* Writes v in decimal, with its zero byte, at p. */
static void number(char *p, long v) {
  char digits[12];
  int n = 0;
  unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
  do
    digits[n++] = (char)('0' + u % 10);
  while (u /= 10);
  if (v < 0)
    *p++ = '-';
  while (n)
    *p++ = digits[--n];
  *p = 0;
}

static __attribute__((noreturn)) void failed(unsigned long n, OSErr err) {
  char text[204] = "cannot load segment ";
  number(text + strlen(text), (long)n + 1);
  put(text, " of the program: error ");
  number(text + strlen(text), err);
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
  if (in && (config.count & TRACED))
    return;
  for (i = 0; i < h->functions; i++)
    *(const char *volatile *)(config.data + t[i].data) = in ? code + t[i].code : s->stubs + STUB * i;
}

extern void (*__mac_segments_report)(void); /* exit.c */

/* The segments' use, on stderr at exit (MAC_MEMORY_REPORT). A program linked
   with --segment-trace also writes its trace to the file that MAC_SEGMENT_TRACE
   names: a line "SEGMENT CODE-OFFSET" (from 1, hexadecimal) for each function,
   which tools/link/segment-order.py turns into the names for --segment-order. */
static void report(void) {
  unsigned long v[12], i;
  static const char *const names[] = {"segments: count=", " loaded=", " kbytes=", " loaded_kbytes=",
                                      " peak_kbytes=", " loads=", " unloads=", " load_ms=",
                                      " rearmed=", " refused=", " reads=", " waiting_kbytes="};
  struct __mac_segments_info m;
  static char lines[4096];
  size_t n = 0;
  const char *name;
  int fd, k;
  char text[40];
  __mac_segments_get_info(&m);
  v[0] = m.count, v[1] = m.loaded, v[2] = m.bytes / 1024, v[3] = m.loaded_bytes / 1024;
  v[4] = m.peak_bytes / 1024, v[5] = m.loads, v[6] = m.unloads, v[7] = m.microseconds / 1000;
  v[8] = m.rearmed, v[9] = m.refused, v[10] = m.reads, v[11] = m.waiting_bytes / 1024;
  for (i = 0; i < 12; i++) {
    text[0] = 0;
    put(text, names[i]);
    number(text + strlen(text), (long)v[i]);
    write(2, text, strlen(text));
  }
  write(2, "\n", 1);
  name = getenv("MAC_SEGMENT_TRACE");
  if (!name || !trace || (fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0)
    return;
  for (i = 0; i < traced && i < TRACE_MAX; i++) {
    unsigned long at = trace[i].code;
    if (n > sizeof lines - 20) {
      write(fd, lines, n);
      n = 0;
    }
    number(lines + n, trace[i].segment + 1);
    n += strlen(lines + n);
    lines[n++] = ' ';
    for (k = 28; k >= 0; k -= 4)
      lines[n++] = "0123456789abcdef"[at >> k & 15];
    lines[n++] = '\n';
  }
  write(fd, lines, n);
  close(fd);
}

/* Gives back what was read ahead. On the main thread, as loading is, so no
   segment is on its way from a block to its slots. */
static void drop_all(void *arg) {
  (void)arg;
  drop_waiting(0);
}

static void unread(void) {
  if (info.waiting_bytes)
    __mac_blue_call(drop_all, NULL);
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
  if ((config.count & TRACED) && !trace) {
    OSErr e;
    Handle t = TempNewHandle(TRACE_MAX * sizeof *trace, &e);
    if (t) {
      HLock(t);
      trace = (struct called *)*t;
    }
  }
  /* The Code Fragment Manager takes the last byte that is free, which the
     system and the other programs need: free code before it comes to that. */
  if ((unsigned long)TempFreeMem() < s->size + RESERVE)
    reclaim(s->size + RESERVE);
  for (again = 0;; again = 1) {
    code = NULL;
    text[0] = 0;
    err = known ? prepare(n, &conn, &code, text) : fnfErr;
    if (err == noErr || again || !((err == fnfErr && find_again()) || reclaim(4 * s->size)))
      break;
  }
  if (err == noErr && ((const struct header *)code)->magic != MAGIC)
    err = cfragFragmentFormatErr;
  if (err != noErr)
    failed(n, err);
  s->conn = conn;
  set_slots(s, code, 1);
  s->base = code;
  s->live = 1;
  __mac_memory_reclaim = reclaim;
  __mac_memory_unread = unread;
  __mac_segments_report = report;
  if ((since_aging += s->size) >= AGE_BYTES)
    age();
  info.loads++;
  info.loaded++;
  info.loaded_bytes += s->size;
  if (info.loaded_bytes > info.peak_bytes)
    info.peak_bytes = info.loaded_bytes;
  Microseconds(&to);
  info.microseconds += to.lo - from.lo;
}

/* The C part of a fault. */
TOGETHER void __mac_segment_load(unsigned long n, char *volatile *slot) {
  struct segment *s = &config.table[n];
  if (!s->base) {
    int saved = errno;
    __mac_blue_call(load, &n);
    errno = saved;
  } else {
    /* aged: this thread is not parked, so the code stays */
    s->live = 1;
    set_slots(s, s->base, 1);
    __atomic_fetch_add(&info.rearmed, 1, __ATOMIC_RELAXED);
  }
  if (slot && (config.count & TRACED)) {
    char *stub = *slot, *code = s->base;
    unsigned long i = (unsigned long)(stub - s->stubs) / STUB, at;
    const struct header *h = (const struct header *)code;
    if (!code)
      return;                           /* freed before this task woke: the stub comes here again */
    if (stub < s->stubs || i >= h->functions)
      return;                           /* another thread was first */
    code += ((const struct slot *)(code + h->table))[i].code;
    at = __atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED);
    if (trace && at < TRACE_MAX) {
      trace[at].segment = n;
      trace[at].code = (unsigned long)(code - s->base);
    }
    *slot = code;
  }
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
      "lwz 3, 100(1)\n\tlwz 4, 96(1)\n\t"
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
  if (n >= COUNT)
    return -1;
  __mac_segment_load(n, NULL);
  return 0;
}

static void age(void) {
  unsigned long i;
  since_aging = 0;
  if (config.count & TRACED)
    return;
  for (i = 0; i < COUNT; i++) {
    struct segment *s = &config.table[i];
    if (s->base && s->live) {
      s->live = 0;
      set_slots(s, s->base, 0);
    }
  }
}

static unsigned long in_use[8192 / 32]; /* a bit for each segment */

/* Marks the segments that a word of [lo, hi) points into. */
static void mark(char *lo, char *hi, char *first, char *last) {
  char *const *p;
  for (p = (char *const *)((unsigned long)lo & ~3UL); (char *)(p + 1) <= hi; p++) {
    char *at = *p;
    unsigned long i;
    if (at < first || at >= last)
      continue;
    for (i = 0; i < COUNT; i++) {
      char *base = config.table[i].base;
      if (base && at >= base && at < base + config.table[i].size) {
        in_use[i / 32] |= 1UL << i % 32;
        break;
      }
    }
  }
}

/* Frees the segments that no thread is in, the aged ones first, until a block
   of want bytes fits in temporary memory (want 0: all of them). */
static __attribute__((noinline)) unsigned long unload(unsigned long want) {
  const struct __mac_stack *stack = __mac_main_stack();
  jmp_buf registers;
  char *sp = __builtin_frame_address(0), *lo, *hi, *first = (char *)~0UL, *last = NULL;
  unsigned long i, bytes = 0;
  int pass, k;
  Size grow;
  bytes = drop_waiting(want);
  if (want && bytes >= want && (unsigned long)TempMaxMem(&grow) >= want)
    return bytes;
  if (!info.loaded || COUNT > sizeof in_use * 8 || __mac_threads_exist() || !stack || sp < stack->lo ||
      sp >= stack->hi || !__mac_mp_stop_world()) {
    info.refused++;
    return bytes;
  }
  setjmp(registers); /* on the stack, to be looked at too */
  __asm__ volatile("" : : "r"(registers) : "memory");
  memset(in_use, 0, sizeof in_use);
  for (i = 0; i < COUNT; i++) {
    char *base = config.table[i].base;
    if (base && base < first)
      first = base;
    if (base && base + config.table[i].size > last)
      last = base + config.table[i].size;
  }
  mark(sp, stack->hi, first, last);
  for (k = 0; __mac_mp_stopped_stack(k, &lo, &hi); k++)
    if (lo)
      mark(lo, hi, first, last);
  for (pass = 0; pass < 2; pass++)
    for (i = 0; i < COUNT; i++) {
      struct segment *s = &config.table[i];
      char *base = s->base;
      if (!base || (pass == 0 && s->live) || in_use[i / 32] >> i % 32 & 1)
        continue;
      set_slots(s, base, 0);
      s->base = NULL;
      CloseConnection(&s->conn);
      if (blocks) {
        DisposeHandle(blocks[i]);
        blocks[i] = NULL;
      }
      info.unloads++;
      info.loaded--;
      info.loaded_bytes -= s->size;
      bytes += s->size;
      if (want && bytes >= want && (unsigned long)TempMaxMem(&grow) >= want)
        goto done;
    }
done:
  __mac_mp_start_world();
  age(); /* what is called from now on is what is needed */
  return bytes;
}

static unsigned long reclaim(unsigned long n) {
  static int busy;
  unsigned long bytes;
  if (busy || __mac_mp_on_task())
    return 0;
  busy = 1;
  bytes = unload(n);
  busy = 0;
  return bytes;
}

unsigned long __mac_segments_unload(void) {
  return __mac_mp_on_task() ? 0 : unload(0);
}

void __mac_segments_get_info(struct __mac_segments_info *out) {
  unsigned long i;
  *out = info;
  out->count = COUNT;
  out->bytes = 0;
  for (i = 0; i < COUNT; i++)
    out->bytes += config.table[i].size;
}
#endif
