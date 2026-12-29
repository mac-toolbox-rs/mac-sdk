/* Segments on 68k (macsegment.h): code that is loaded when it is first called.
 *
 * `code-ld --segment-size KB` cuts the program's code into segments, which are
 * in its data fork. The image in CODE 1 has the C library, the constants, the
 * data and a jump table: 8 bytes for each function that is called from outside
 * its segment or whose address is taken. While the segment is out they are
 *
 *     jsr __mac_segment_fault
 *     dc.w segment
 *
 * and while it is loaded
 *
 *     jmp function
 *     dc.w segment
 *
 * which is how Apple's Segment Loader does it (LoadSeg, UnloadSeg), but with
 * 32-bit addresses in place of offsets from A5, and with the code in the data
 * fork, since a resource fork can address only 16 MB. A segment's pointers are
 * relocated when it is loaded. It lies in a slot; all slots have the same size.
 * A large function has several slots next to each other.
 *
 * Temporary memory is where other programs start, and each needs one free
 * block for its partition, so segments must not lie about in it. The slots are
 * in chunks: the first (FIRST) has the loader's own tables too and stays. More
 * (NEXT) are taken only while KEEP bytes in one piece are left after it, or
 * half of what was free at first. A Mac with less memory loads its segments
 * over each other in the first chunk (half as large when less than SMALL is
 * free), and takes small ones only for what is running at the same time. Low
 * slots are used first, so that what stays on the stack for long is low, and
 * the chunks above can go.
 *
 * A program must not keep an address inside a function (GCC's labels as
 * values) from one call to the next: the segment can be somewhere else then.
 * code-ld keeps functions with tables of such addresses in the image.
 *
 * The constants that only segments use are not in the image either, unless many
 * do. They are in pages: one for each segment, with what it alone uses, and
 * small ones with what several share. A page is loaded with the first segment
 * that refers to it, and then stays, for pointers to it can be anywhere.
 */
#if defined(__m68k__)
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <Files.h>
#include <MacMemory.h>
#include <Processes.h>
#include <Timer.h>
#include <macsegment.h>
#include <macstack.h>
#include "macos.h"

struct entry {
  unsigned short op;                    /* jsr or jmp, with a long address */
  void *to;
  unsigned short segment;
} __attribute__((packed, aligned(2)));

/* One segment; the linker writes the first four. */
struct segment {
  unsigned long offset, size;           /* in the data fork */
  unsigned long kept;                   /* what stays in memory: code, entries, patches */
  struct entry *entries;
  char *base;                           /* the code, or NULL when it is out */
  unsigned short live;                  /* 0: its entries lead to the loader (age) */
  unsigned short used;                  /* unload: a return address is in it */
  unsigned long pages;                  /* how many pages of constants it refers to */
};

/* A page of constants; the linker writes the first four. */
struct page {
  unsigned long offset, size;           /* in the data fork */
  unsigned long kept;                   /* the constants */
  unsigned long pages;                  /* the pages that it refers to */
  char *base;                           /* where they are, or NULL */
};

struct header {
  unsigned long magic, code, entries, patches, self, outer, pages;
};

#define MAGIC 0x53454738UL /* 'SEG8' */
#define CONSTANTS 0x434F4E38UL /* 'CON8' */
#define JSR 0x4EB9
#define JMP 0x4EF9

/* The linker finds this by its name and magic number, and fills it. */
struct {
  unsigned long magic, count;
  struct segment *table;
  unsigned long slot;                   /* the largest segment, but for single large functions */
  unsigned long cache;                  /* bytes of code to keep at most, 0: what memory allows */
  unsigned long npages;
  struct page *pages;
} __mac_segment_config = {MAGIC, 0, 0, 0, 0, 0, 0};
#define config __mac_segment_config

extern char __start[];                  /* the image */
extern void __mac_segment_fault(void);
extern const char *__mac_thread_stacks(void (*walk)(const char *fp, const char *top));   /* thread.c */
extern const struct __mac_stack *__mac_main_stack(void);
extern unsigned long (*__mac_memory_reclaim)(unsigned long n); /* pool.c */
extern void (*__mac_segments_report)(void); /* exit.c */
extern void (*__mac_segments_settings)(void);

enum { FIRST = 512 * 1024L, NEXT = 256 * 1024L, KEEP = 3 * 1024 * 1024L, SMALL = 1536 * 1024L, CHUNKS = 200 };

/* What slots with constants hold, and the second and later slots of a segment. */
static struct segment constant, more;
static struct segment *loading;          /* it must not go */

static struct slot {
  char *at;
  struct segment *in;                   /* or NULL */
  unsigned long chunk;
} *slots;                               /* in the order of their addresses */
#define SLOTS(size) (((size) + config.slot - 1) / config.slot)
static unsigned long nslots, most_slots; /* most: what the table has room for */
static Handle chunks[CHUNKS];           /* locked, or NULL */
static unsigned long nchunks;
static unsigned long held, peak_held;   /* bytes in chunks */
static unsigned long constant_bytes;    /* of constants, which stay */
static const char *trace;               /* MAC_SEGMENT_TRACE */
static char *traced;                    /* lines not in the file yet */
static unsigned long traced_size;
#define TRACED 65536UL

static struct __mac_segments_info info;
static unsigned long file_bytes;
static short ref;                       /* the data fork */
static char *lists;                     /* a segment's lists of relocations */
static unsigned long since_aging;
static unsigned long limit;
static unsigned long keep;              /* KEEP, or half of what there was at first */

static void flush(void) {
  __asm__ volatile(".short 0xA0BD" : : : "d0", "d1", "a0", "a1", "memory"); /* _FlushCodeCache */
}

static void number(char *p, unsigned long u) {
  char digits[12];
  int n = 0;
  do
    digits[n++] = (char)('0' + u % 10);
  while (u /= 10);
  while (n)
    *p++ = digits[--n];
  *p = 0;
}

static __attribute__((noreturn)) void failed(unsigned long n, long err) {
  char text[120] = "cannot load segment ";
  number(text + strlen(text), n + 1);
  strcat(text, " of the program: error -");
  number(text + strlen(text), (unsigned long)-err);
  strcat(text, err == memFullErr ? " (not enough memory)\n" : "\n");
  write(2, text, strlen(text));
  _exit(126);
}

static void report(void) {
  static const char *const names[] = {
      "segments: count=", " loaded=", " kbytes=", " loaded_kbytes=", " peak_kbytes=", " loads=",
      " unloads=", " load_ms=", " rearmed=", " refused=", " read_kbytes=", " image_kbytes=",
      " peak_held_kbytes=", " constant_kbytes="};
  struct __mac_segments_info m;
  unsigned long v[14];
  char text[40];
  int i;
  extern char __reloc_table[];
  __mac_segments_get_info(&m);
  v[0] = m.count, v[1] = m.loaded, v[2] = m.bytes / 1024, v[3] = m.loaded_bytes / 1024;
  v[4] = m.peak_bytes / 1024, v[5] = m.loads, v[6] = m.unloads, v[7] = m.microseconds / 1000;
  v[8] = m.rearmed, v[9] = m.refused, v[10] = file_bytes / 1024;
  v[11] = (unsigned long)&__reloc_table / 1024;
  v[12] = peak_held / 1024, v[13] = constant_bytes / 1024;
  for (i = 0; i < 14; i++) {
    strcpy(text, names[i]);
    number(text + strlen(text), v[i]);
    write(2, text, strlen(text));
  }
  write(2, "\n", 1);
}

/* What the environment says. The first segments may load before a program that
   another one started has its environment, so exit.c calls this again then. */
static void settings(void) {
  const char *cache;
  OSErr err;
  cache = getenv("MAC_SEGMENT_CACHE");
  limit = cache ? strtoul(cache, NULL, 10) * 1024 : config.cache;
  cache = getenv("MAC_SEGMENT_TRACE");
  if (cache) {
    Handle h = TempNewHandle(TRACED, &err);
    if (h) {
      HLock(h);
      traced = *h;
      trace = cache;
    }
  }
}

static void open_file(void) {
  ProcessSerialNumber me = {0, kCurrentProcess};
  ProcessInfoRec p;
  FSSpec program;
  OSErr err;
  memset(&p, 0, sizeof p);
  p.processInfoLength = sizeof p;
  p.processAppSpec = &program;
  err = GetProcessInformation(&me, &p);
  if (err == noErr)
    err = FSpOpenDF(&program, fsRdPerm, &ref);
  if (err == noErr) {
    /* A second copy that runs has no segments, but says where they are (spawn.c). */
    struct {
      long magic;
      FSSpec original;
    } at;
    long n = 4 + sizeof at.original; /* sizeof at has padding with -malign-int */
    err = FSRead(ref, &n, &at);
    if (err == noErr && at.magic == 'SEGF') {
      FSClose(ref);
      err = FSpOpenDF(&at.original, fsRdPerm, &ref);
    }
    if (err == eofErr)
      err = noErr;
  }
  if (err != noErr)
    failed(0, err);
  config.slot = (config.slot + 3) & ~3UL;
  settings();
  __mac_segments_settings = settings;
  __mac_segments_report = report;
}

static void arm(struct segment *s, int in) {
  const struct header *h = (const struct header *)s->base;
  const unsigned long *at = (const unsigned long *)(s->base + sizeof *h + h->code);
  char *code = s->base + sizeof *h;
  unsigned long i;
  for (i = 0; i < h->entries; i++) {
    s->entries[i].op = in ? JMP : JSR;
    s->entries[i].to = in ? (void *)(code + at[i]) : (void *)__mac_segment_fault;
  }
  s->live = (unsigned short)in;
}

static void age(void) {
  unsigned long i;
  since_aging = 0;
  for (i = 0; i < nslots; i++)
    if (slots[i].in && slots[i].in->live)
      arm(slots[i].in, 0);
}

/* The segment whose code is at p, or NULL. */
static struct segment *owner(const char *p) {
  unsigned long lo = 0, hi = nslots;
  if (!nslots || p < slots[0].at || p >= slots[nslots - 1].at + config.slot)
    return NULL;
  while (hi - lo > 1) {
    unsigned long mid = (lo + hi) / 2;
    if (slots[mid].at <= p)
      lo = mid;
    else
      hi = mid;
  }
  if (!slots[lo].in || p >= slots[lo].at + config.slot)
    return NULL;
  while (slots[lo].in == &more)
    lo--;
  return slots[lo].in == &constant ? NULL : slots[lo].in;
}

/* Tells if a jsr or a bsr can end at p, so that p can be a return address. */
static int after_call(const char *p) {
  const unsigned short *w = (const unsigned short *)p;
  int i;
  for (i = 1; i <= 4; i++)
    if ((w[-i] & 0xFFC0) == 0x4E80 || (w[-i] & 0xFF00) == 0x6100)
      return 1;
  return 0;
}

static int in_image(const char *p) {
  extern char __reloc_table[];
  return p >= __start + 8 && p < __start + (unsigned long)&__reloc_table;
}

/* Marks the segments that a word on the stack can be a return address into. It
   can be at any even address. */
static void mark(const char *sp, const char *top) {
  for (; sp + 4 <= top; sp += 2) {
    const char *p = *(char *const *)sp;
    struct segment *s = (unsigned long)p & 1 ? NULL : owner(p);
    if (s && after_call(p))
      s->used = 1;
  }
}

/* Tells if a function's frame is at fp: its A6, and then where it returns to. */
static int is_frame(const char *fp, const char *top) {
  const char *ret;
  if (((unsigned long)fp & 1) || fp + 8 > top)
    return 0;
  ret = ((const char *const *)fp)[1];
  return !((unsigned long)ret & 1) && (in_image(ret) || owner(ret)) && after_call(ret);
}

/* Marks the segments that a function is running in, by the frames that A6
   links. Old return addresses are all over a deep stack, so looking at every
   word of it would keep twice as much. A function without a frame may lie
   between two others only in the image (the C library's assembly), so where a
   call comes from there, all words up to the next frame count; and all words
   above a frame that does not lead to another one. */
static void walk(const char *fp, const char *top) {
  for (;;) {
    const char *up = ((const char *const *)fp)[0], *ret = ((const char *const *)fp)[1];
    struct segment *s = owner(ret);
    int linked = up > fp && is_frame(up, top);
    if (s)
      s->used = 1;
    if (!s || !linked)
      mark(fp + 8, linked ? up : top);
    if (!linked)
      return;
    fp = up;
  }
}

static void drop(struct slot *t) {
  struct segment *s = t->in;
  if (s->live)
    arm(s, 0);
  s->base = NULL;
  do
    t++->in = NULL;
  while (t < slots + nslots && t->in == &more);
  info.unloads++;
  info.loaded--;
  info.loaded_bytes -= s->kept;
}

/* Gives the memory of a chunk back when all its slots are free. Gives its bytes. */
static unsigned long give(unsigned long chunk) {
  unsigned long i, first, n = 0, bytes = 0;
  if (!chunk)                           /* it has the tables */
    return 0;
  for (first = 0; first < nslots && slots[first].chunk != chunk; first++)
    ;
  for (i = first; i < nslots && slots[i].chunk == chunk; i++, n++) {
    if (slots[i].in)
      return 0;
    bytes += config.slot;
  }
  memmove(&slots[first], &slots[first + n], (nslots - first - n) * sizeof *slots);
  nslots -= n;
  held -= bytes;
  DisposeHandle(chunks[chunk]);
  chunks[chunk] = NULL;
  nchunks--;
  return bytes;
}

/* Marks the segments that a function is running in. Gives 0 when that cannot be told. */
static __attribute__((noinline)) int find_used(void) {
  const char *fp = __builtin_frame_address(0);
  const struct __mac_stack *stack = __mac_main_stack();
  const char *top;
  unsigned long i;
  for (i = 0; i < nslots; i++)
    if (slots[i].in)
      slots[i].in->used = 0;
  top = __mac_thread_stacks(walk);
  if (!top)
    top = stack->hi;
  if (fp >= top || (top == stack->hi && fp < stack->lo)) {
    info.refused++;
    return 0;
  }
  walk(fp, top);
  constant.used = 1;
  if (loading)
    loading->used = 1;
  return 1;
}

/* Frees segments that are not in use, the aged ones first, until it has freed
   want of them. Gives how many it freed. */
static unsigned long unload(unsigned long want) {
  unsigned long i, n = 0;
  static unsigned long hand;            /* go round, so that all have their turn */
  int pass;
  if (!find_used())
    return 0;
  for (pass = 0; pass < 2 && n < want; pass++)
    for (i = 0; i < nslots && n < want; i++) {
      struct slot *t = &slots[hand++ % nslots];
      if (!t->in || t->in == &more || t->in->used || (pass == 0 && t->in->live))
        continue;
      drop(t);
      n++;
    }
  age();
  return n;
}

/* The first of n free slots next to each other, or NULL. With evict, segments
   that are not in use go for it, where the fewest are lost. */
static struct slot *free_slots(unsigned long n, int evict) {
  unsigned long i, k, best = ~0UL, at = 0;
  if (evict && !find_used())
    evict = 0;
  for (i = 0; i + n <= nslots; i++) {
    unsigned long cost = 0;
    if (slots[i].in == &more)
      continue;
    for (k = 0; k < n; k++) {
      const struct slot *t = &slots[i + k];
      if (t->chunk != slots[i].chunk || (t->in && (!evict || (t->in != &more && t->in->used))))
        break;
      if (t->in)
        cost += t->in->live ? 3 : 2;
    }
    if (k < n) {
      if (k)                            /* none that begins before that slot */
        i += slots[i + k].chunk != slots[i].chunk ? k - 1 : k;
      continue;
    }
    if (cost < best)
      best = cost, at = i;
    if (!cost)
      break;
  }
  if (best == ~0UL)
    return NULL;
  for (k = 0; k < n; k++)
    if (slots[at + k].in)
      drop(&slots[at + k]);
  return &slots[at];
}

/* Gives back every chunk but the first that no function is running in. Gives how
   many bytes that were; *fits tells if n bytes fit in temporary memory now. */
static unsigned long make_room(unsigned long n, int *fits) {
  unsigned long i, bytes = 0;
  Size grow;
  if (nchunks > 1) {
    unload(nslots);
    for (i = 1; i < CHUNKS; i++)
      if (chunks[i])
        bytes += give(i);
  }
  *fits = (unsigned long)TempMaxMem(&grow) >= n;
  return bytes;
}

/* Memory is short (pool.c): give back slots. */
static unsigned long reclaim(unsigned long n) {
  static int busy;
  unsigned long bytes;
  int fits;
  if (busy)
    return 0;
  busy = 1;
  bytes = make_room(n, &fits);
  flush();
  busy = 0;
  return bytes;
}

/* Takes a chunk of n slots. The first has the table of all slots that there can
   be and the buffer for the lists of any segment too. */
static int add_chunk(unsigned long n) {
  OSErr err;
  Handle h;
  char *at;
  unsigned long i, k, c, tables = 0, longest = 0, all = 0, constants = 0;
  for (c = 0; c < CHUNKS && chunks[c]; c++)
    ;
  if (c == CHUNKS)
    return 0;
  if (!slots) {
    for (i = 0; i < config.count; i++) {
      const struct segment *s = &config.table[i];
      unsigned long rest = s->size - s->kept - sizeof(struct header);
      if (rest > longest)
        longest = rest;
      all += SLOTS(s->kept + sizeof(struct header));
    }
    for (i = 0; i < config.npages; i++) {
      const struct page *p = &config.pages[i];
      if (p->size - p->kept > longest)
        longest = p->size - p->kept;
      constants += p->kept;
    }
    all += 2 * SLOTS(constants) + 8;    /* what is left of a slot can be too small */
    longest = (longest + 3) & ~3UL;
    most_slots = all + n;
    tables = longest + most_slots * sizeof *slots;
  }
  if (nslots + n > most_slots)
    return 0;
  h = TempNewHandle((Size)(tables + n * config.slot), &err);
  if (!h)
    return 0;
  HLock(h);
  at = StripAddress(*h);
  if (tables) {
    slots = (struct slot *)at;
    lists = at + most_slots * sizeof *slots;
    at += tables;
  }
  chunks[c] = h;
  nchunks++;
  held += n * config.slot;
  if (held > peak_held)
    peak_held = held;
  for (i = 0; i < nslots && slots[i].at < at; i++)
    ;
  memmove(&slots[i + n], &slots[i], (nslots - i) * sizeof *slots);
  nslots += n;
  for (k = 0; k < n; k++) {
    slots[i + k].at = at + k * config.slot;
    slots[i + k].in = NULL;
    slots[i + k].chunk = c;
  }
  return 1;
}

/* Adds a chunk of n slots or more. With must, KEEP and the limit do not count. */
static int more_slots(unsigned long n, int must) {
  Size grow;
  unsigned long room = (unsigned long)TempMaxMem(&grow), want;
  if (!slots) {
    want = room < SMALL ? FIRST / 2 : FIRST;
    keep = room / 2 < KEEP ? room / 2 : KEEP;
  } else {
    want = must || keep < KEEP ? NEXT / 4 : NEXT; /* memory is short */
  }
  want /= config.slot;
  if (want < n)
    want = n;
  if (!must && slots) {
    if (limit && held + want * config.slot > limit)
      return 0;
    if (room < want * config.slot + keep)
      return 0;
  } else if (limit && held + want * config.slot > limit) {
    want = limit > held ? (limit - held) / config.slot : 0;
    if (want < n)
      want = n;
  }
  while (!add_chunk(want)) {
    if (want == n)
      return 0;
    want /= 2;
    if (want < n)
      want = n;
  }
  return 1;
}

/* Free slots for size bytes. */
static struct slot *take(unsigned long size) {
  unsigned long n = SLOTS(size);
  struct slot *t = free_slots(n, 0);
  if (!t && more_slots(n, 0))
    t = free_slots(n, 0);
  if (!t && n == 1 && unload(nslots / 16 + 1))
    t = free_slots(n, 0);
  if (!t)
    t = free_slots(n, 1);
  if (!t && more_slots(n, 1))
    t = free_slots(n, 0);
  return t;
}

/* Says what n bytes at t hold. */
static void hold(struct slot *t, unsigned long size, struct segment *what, struct segment *rest) {
  unsigned long n = SLOTS(size);
  t->in = what;
  while (--n)
    (++t)->in = rest;
}

/* Adds base to the pointers of a list (code-ld's finishSegments). */
static void relocate(char *code, const unsigned char *p, const unsigned char *end, unsigned long base) {
  while (p < end) {
    unsigned long d = *p++;
    if (d == 255) {
      d = (unsigned long)p[0] << 16 | (unsigned long)p[1] << 8 | p[2];
      p += 3;
    }
    code += 2 * d;
    *(unsigned long *)code += base;
  }
}

static OSErr get(void *to, long n) {
  OSErr err = FSRead(ref, &n, to);
  file_bytes += (unsigned long)n;
  return err;
}

/* Memory for constants, which stay: slots are filled up with them one after the
   other. What is left of the last few slots is remembered. */
static char *place(unsigned long n) {
  static struct { char *at; unsigned long left; } open[8];
  struct slot *t;
  unsigned long slots_of;
  unsigned i, least = 0;
  char *at;
  for (i = 0; i < 8; i++)
    if (open[i].left >= n) {
      at = open[i].at;
      open[i].at += n;
      open[i].left -= n;
      return at;
    }
  t = take(n);
  if (!t)
    return NULL;
  hold(t, n, &constant, &constant);
  slots_of = SLOTS(n) * config.slot;
  n = slots_of - n;                     /* what is left */
  for (i = 1; i < 8; i++)
    if (open[i].left < open[least].left)
      least = i;
  if (n > open[least].left) {
    unsigned long used = slots_of - n;
    open[least].at = t->at + used;
    open[least].left = n;
  }
  return t->at;
}

/* Pages that have their place but are not read yet: a list through their first long. */
static struct page *unread;

/* The place of a page, which is read later when it is not in memory. */
static unsigned long page_base(unsigned long n) {
  struct page *p = &config.pages[n];
  if (!p->base) {
    p->base = place(p->kept);
    if (!p->base)
      failed((unsigned long)(loading - config.table), memFullErr);
    *(struct page **)p->base = unread;
    unread = p;
    constant_bytes += p->kept;
  }
  return (unsigned long)p->base;
}

/* Relocates what is at code, with the pages it refers to and the lists that follow them. */
static void relocate_all(char *code, unsigned long pages, unsigned long self, unsigned long outer) {
  const unsigned short *of = (const unsigned short *)lists;
  const unsigned char *list = (const unsigned char *)(of + 2 * pages);
  relocate(code, list, list + self, (unsigned long)code);
  list += self;
  relocate(code, list, list + outer, (unsigned long)__start);
  list += outer;
  for (; pages; pages--, of += 2) {
    relocate(code, list, list + of[1], page_base(of[0]));
    list += of[1];
  }
}

static OSErr read_pages(void) {
  while (unread) {
    struct page *p = unread;
    unsigned long head[3];
    OSErr err;
    unread = *(struct page **)p->base;
    err = SetFPos(ref, fsFromStart, (long)p->offset);
    if (err == noErr)
      err = get(head, sizeof head);
    if (err == noErr)
      err = get(p->base, (long)p->kept);
    if (err == noErr)
      err = get(lists, (long)(p->size - p->kept - sizeof head));
    if (err == noErr && head[0] != CONSTANTS)
      err = badFormat;
    if (err != noErr)
      return err;
    relocate_all(p->base, p->pages, head[1], head[2]);
  }
  return noErr;
}

static void load(struct segment *s) {
  UnsignedWide from, to;
  struct slot *t;
  struct header *h;
  unsigned long size, rest, i, *at;
  OSErr err;
  char *code;
  Microseconds(&from);
  if (!ref)
    open_file();
  size = (s->kept + sizeof *h + 3) & ~3UL;
  t = take(size);
  if (!t)
    failed((unsigned long)(s - config.table), memFullErr);
  h = (struct header *)t->at;
  code = t->at + sizeof *h;
  rest = s->size - s->kept - sizeof *h;
  err = SetFPos(ref, fsFromStart, (long)s->offset);
  if (err == noErr)
    err = get(t->at, (long)(s->kept + sizeof *h));
  if (err == noErr)
    err = get(lists, (long)rest);
  if (err == noErr && h->magic != MAGIC)
    err = badFormat;
  if (err != noErr)
    failed((unsigned long)(s - config.table), err);
  hold(t, size, s, &more);
  s->base = t->at;
  loading = s;
  relocate_all(code, h->pages, h->self, h->outer);
  err = read_pages();
  loading = NULL;
  if (err != noErr)
    failed((unsigned long)(s - config.table), err);
  at = (unsigned long *)(code + h->code) + h->entries;
  for (i = 0; i < h->patches; i++)
    *(char **)(__start + at[2 * i]) = code + at[2 * i + 1];
  __mac_memory_reclaim = reclaim;
  since_aging++;
  if (since_aging >= nslots / 4 && nslots > 16 && !trace)
    age();
  info.loads++;
  info.loaded++;
  info.loaded_bytes += s->kept;
  if (info.loaded_bytes > info.peak_bytes)
    info.peak_bytes = info.loaded_bytes;
  Microseconds(&to);
  info.microseconds += to.lo - from.lo;
}

/* The first calls are those of constructors, when files cannot be opened yet:
   the lines wait until it works. */
static void trace_line(const char *line) {
  static int fd = -1;
  size_t n = strlen(line);
  if (traced_size + n <= TRACED) {
    memcpy(traced + traced_size, line, n);
    traced_size += n;
  }
  if (fd < 0)
    fd = open(trace, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd >= 0) {
    write(fd, traced, traced_size);
    traced_size = 0;
  }
}

/* The C part of a fault: e is the entry that was called. */
void __mac_segment_load(struct entry *e) {
  struct segment *s = &config.table[e->segment];
  int saved = errno;
  if (!s->base)
    load(s);
  else
    info.rearmed++;
  if (trace) {
    const struct header *h = (const struct header *)s->base;
    unsigned long at = ((const unsigned long *)(s->base + sizeof *h + h->code))[e - s->entries];
    char line[24];
    int i;
    e->to = s->base + sizeof *h + at;
    e->op = JMP;
    s->live = 1;
    number(line, e->segment);
    i = (int)strlen(line);
    line[i++] = ' ';
    line[i + 6] = '\n';
    line[i + 7] = 0;
    for (int k = 5; k >= 0; k--, at >>= 4)
      line[i + k] = "0123456789abcdef"[at & 15];
    trace_line(line);
  } else {
    arm(s, 1);
  }
  flush();
  errno = saved;
}

/* An entry's jsr comes here. Its return address is 6 after the entry, and is
   made the address of the entry, which is a jmp when it is called again. All
   registers are as the caller of the function left them. The caller's return
   address and A6 are put on the stack as a frame, for walk(). */
__attribute__((naked)) void __mac_segment_fault(void) {
  __asm__("sub.l #6, (%sp)\n\t"
          "movem.l %d0-%d1/%a0-%a1, -(%sp)\n\t"
          "move.l (16,%sp), %d0\n\t"
          "move.l (20,%sp), -(%sp)\n\t"
          "move.l %a6, -(%sp)\n\t"
          "move.l %sp, %a6\n\t"
          "move.l %d0, -(%sp)\n\t"
          "jsr __mac_segment_load\n\t"
          "lea (4,%sp), %sp\n\t"
          "move.l (%sp)+, %a6\n\t"
          "lea (4,%sp), %sp\n\t"
          "movem.l (%sp)+, %d0-%d1/%a0-%a1\n\t"
          "rts\n\t");
}

int __mac_segment_preload(unsigned long n) {
  if (n >= config.count)
    return -1;
  if (!config.table[n].base) {
    load(&config.table[n]);
    arm(&config.table[n], 1);
    flush();
  }
  return 0;
}

unsigned long __mac_segments_unload(void) {
  unsigned long n = unload(nslots);
  flush();
  return n * config.slot;
}

void __mac_segments_get_info(struct __mac_segments_info *out) {
  unsigned long i;
  *out = info;
  out->count = config.count;
  out->bytes = 0;
  for (i = 0; i < config.count; i++)
    out->bytes += config.table[i].kept;
}
#endif
