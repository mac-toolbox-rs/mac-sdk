# Segments

A PowerPC program built from a large code base (LLVM, rustc) has megabytes of
code, of which one run uses a small part. Mac OS reads all of it into memory at
launch when virtual memory is off. `pef-ld --segment-size` cuts the code into
segments that the Code Fragment Manager loads when they are first called, and
that the C library frees when memory runs out.

```
pef-ld --segment-size 64 --segment-order order.txt ... -o Program.bin
```

The program needs no change, and function pointers, C++ exceptions, `setjmp`
and threads work as before. For 68k programs see [68k](#68k).

## Is it worth it?

- **Virtual memory off:** yes. All code of a program without segments is in
  memory.
- **Virtual memory on:** mostly not. Mac OS maps the code from the file and
  reads the pages that are used, so it takes no temporary memory. Segments cost
  a little time then.

## Order

In link order a program soon needs nearly every segment, because it uses a few
functions of nearly every object file. So tell the linker which functions
belong together:

1. Link with `--segment-size 256 --segment-trace --map trace.map`.
2. Run the program in different ways, with `MAC_MEMORY_REPORT=1` and
   `MAC_SEGMENT_TRACE=FILE` in its environment. Each run writes the functions
   it called, in the order of their first calls.
3. `python3 tools/link/segment-order.py trace.map FILE... > order.txt`
4. Link with `--segment-order order.txt`.

Functions that all runs used come first, then those of all runs but one, and so
on; what no run used comes last. The order names functions, so it stays useful
after the program changes.

## What stays in memory

The C, C++ and Toolbox libraries, constants, the functions that `--resident
GLOB` names (with the leading dot: `.name`), and what they need to load a
segment. **Code that runs at interrupt level must be resident**: completion
routines, Time Manager tasks, deferred tasks. So must the code of a task that
the program makes with `MPCreateTask` itself. The linker cannot see either.

## How memory comes back

When the pool or a segment gets no temporary memory, the main thread frees
segments:

- Now and then all segments are *aged*: their entry points lead to the loader
  again, but the code stays. The next call only sets the entry points back. A
  segment that is still aged when memory runs out has not been called since,
  and is freed first.
- A segment is freed only when no thread is in it. A thread that sleeps in the
  C library (a lock, a file call, `sleep`, waiting for memory) has its registers
  on its stack, and the main thread looks at the stacks of all threads for
  addresses in the segment. If a thread computes and does not sleep within 8
  ms, nothing is freed this time (`refused` in the report).
- Nothing is freed while the program has cooperative threads.

`macsegment.h` has functions to load a segment early and to free all unused
ones. `MAC_MEMORY_REPORT=1` prints the counts at exit.

## Reading ahead

Reading one segment takes about as long as reading 1 MB, so while more than 48
MB of temporary memory are free, a load also reads the segments next to it.
They wait in memory without being prepared (`waiting_kbytes` in the report) and
are the first to go when memory runs out, before any segment that was called.
With less free memory, segments are read one at a time.

## Limits

- Not with `--shared` or `--debug-file`.
- Thread stacks come from the partition, not from temporary memory. Give a
  program with threads a small `--pool`, which grows outside the partition
  (`--overflow-max` is half of the free memory unless given).

## 68k

`code-ld` has the same options, and a program needs no change here either:

```
code-ld --segment-size 64 --segment-cache 6144 --segment-order order.txt ... -o Program.bin
```

A 68k Mac has no Code Fragment Manager to load the segments (CFM-68K came late
and is not used here), so the C library does it (`runtime/libc/segment68.c`),
the way Apple's Segment Loader does: a jump table entry of 8 bytes for each
function that is called from outside its segment or whose address is taken
leads to the loader, or, once the segment is in, to the function. Apple's own
loader cannot be used for a large program: its segments are resources, which
must lie in the first 16 MB of the file, and its code is addressed from A5
with 16 bits. Here the segments are in the data fork and all addresses have 32
bits.

- **It is needed, not only useful.** A program whose code and constants are
  larger than 16 MB does not start as one CODE resource.
- **Virtual memory on:** segments are worth it too, unlike on PowerPC. The
  code of a 68k program is not mapped from its file, but read into memory at
  launch, and virtual memory then writes it to the disk and reads it back (from
  *Inside Macintosh*; not measured).
- `--segment-cache KB` (or `MAC_SEGMENT_CACHE` in the environment) is the most
  code to keep. Better give none: code is then kept until memory runs out, and
  a cache that is smaller than what the program uses at a time loads the same
  segments again and again.
- **The heap** may take all temporary memory but an eighth (128 KB at the
  least), not half of it as in other programs: code gives way to it.
- **No fragmentation:** segments and pages lie in slots of one size, in chunks
  of temporary memory. A slot that is freed fits the next segment, and a chunk
  whose slots are all free goes back to the Mac.
- **Constants** that only the program's own code uses are cut into pages, which
  are loaded and freed like code. A constant with addresses in it is relocated
  when its page is loaded.
- **Frame pointers:** compile with `-fno-omit-frame-pointer` (Rust: `-C
  force-frame-pointers`). The loader finds the code in use by following %a6
  through the stack. Code without frames that calls into another segment can be
  freed while it is still to return there.
- **No addresses of labels** (`&&label`) kept in static tables of code in
  segments: a segment that is loaded again lies somewhere else.
- **Resident:** the libraries given with `-l`, constants and data, what
  `--resident GLOB` names, functions with unwind tables (`-fno-exceptions
  -fno-asynchronous-unwind-tables` leaves them out), and what is reached with a
  PC-relative reference (compile with `-mcmodel=large`).
- **Trace:** `MAC_SEGMENT_TRACE` works without `MAC_MEMORY_REPORT`. Constructors
  load segments before `main`, so the variable must be set by the program that
  starts this one, or in a resident constructor of priority 101.
- **Threads:** the stacks of all threads are followed, each from where it last
  gave way in the library. A thread that calls `YieldToAnyThread` itself is not
  seen: use `sched_yield`.
