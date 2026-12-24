# Building applications

`tools/macapp.py` compiles C sources with this SDK's headers and links
them into an application, fat (68k and PowerPC) by default:

```sh
CLANG=path/to/clang python3 tools/macapp.py -o Hello.bin examples/hello.c
python3 tools/macapp.py --cpu 68k -o Hello68.bin examples/hello.c -- -DDEBUG
hmount disk.img && hcopy -m Hello.bin :Hello && humount
```

Flags after `--` go to clang. The output is MacBinary II, for
hfsutils' `hcopy -m`. The MacBinary dates are the time of the build.
Set `SOURCE_DATE_EPOCH` (seconds since 1970) to use a fixed date.
`--name`, `--creator` and `--size` (the memory
partition in KB) set the Finder name, the creator code and the `SIZE`
resource; `--carbon` imports from CarbonLib first on PowerPC;
`--console window` puts the C library's `stdin`, `stdout` and `stderr`
in a window instead of files (see The C library).
`--type` sets the file type (for example `APPC` for a control panel
that is an application, or `appe` for a program that the system starts
from the Extensions folder). `--background-only` sets `onlyBackground`
in the `SIZE` resource, for a faceless background application.
`--code-resource TYPE,ID` (68k, with `--no-libc`) makes a file with one
code resource in place of an application: for example a screen saver
module, an `INIT` or a `WDEF`. See `codelink.py` below.
When a 68k program's data is out of the 16-bit PC-relative reach (a
program over about 32 KB), `tools/macapp.py` compiles it again with
`-mcmodel=large`, and says so; `--large` does that from the start. The
runtime and C libraries are built that way, which costs about 1% in
size.

The linkers it runs are in `tools/link/` and can be used on their own:

- `codelink.py` links the ELF objects that clang's `m68k-apple-macos`
  target makes, with `start.S` first, into one CODE 1 resource linked
  at address 0, followed by a table of the absolute pointers in it.
  CODE 0 is a one-entry jump table. At launch `start.S` adds the load
  address to each pointer, calls `_FlushCodeCache` where the trap exists
  (not on the 64K ROM, nor on System 6 on a Mac Plus or SE) and calls
  `main`. Code compiled as usual reaches its data PC-relative, within
  32 KB; code compiled with `-mcmodel=large` uses 32-bit addresses,
  which `start.S` relocates, and can be any size. Calls are 32-bit
  either way.
- With `--code-resource TYPE,ID`, `codelink.py` writes the image as one
  resource of that type and ID, with `start-coderes.S` first in place
  of `start.S`. The owner of the resource calls its first byte. The
  handle can move between two calls, so each call compares the load
  address with the address of the last relocation, and when they are
  different, adds the difference to each pointer of the table and
  flushes the cache. Then it jumps to `main` with the caller's stack
  and registers: `main` gets the caller's arguments as they are (for a
  Pascal caller, give `main` in assembly, or a C function behind a small
  assembly entry). A code resource has no A5 world: do not use the
  QuickDraw globals (`qd`).
- `peflink.py` links the XCOFF objects that `powerpc-apple-macos9`
  makes into a PEF application (a `cfrg` 0 resource, the PEF container
  in the data fork). Each imported call gets a glue stub that restores
  the TOC. The linker merges the TOC entries that hold the same address,
  and the TOC can be up to 64 KiB: when it is larger than 32 KiB, r2
  points 32 KiB into it. The word at r2 stays empty: a TOC entry there
  would have the offset 0, which means `catch (...)` in the table of the
  types that a function catches. It finds which shared library exports each name in
  `imports.json` (from Retro68's import libraries, by `gen-imports.py`;
  `macos-exports.py` makes one from a real System Folder and ROM).
  InterfaceLib wins a name that other libraries also export. These
  libraries are imported weakly: CarbonLib, `Apple;Carbon;Networking`,
  ControlStripLib, ThreadsLib, the Open Transport libraries
  (`OTClientLib`, `OTClientUtilLib`, `OTInetClientLib` and
  `OTUtilityLib`), `OpenGLLibrary`, `OpenGLUtility`, MPLibrary and
  DriverServicesLib (which has `UpTime`; System 7.5.2 and later on PCI
  Power Macs). A program also starts on a System without a weak library.
  Then the address of each function of the library is 0
  (`kUnresolvedCFragSymbolAddress`), and the program must examine it
  before the first call: `if (UpTime != NULL)`. `Multiprocessing.h`,
  `DriverServices.h` and the OpenGL headers declare their functions with
  `__attribute__((weak))` on PowerPC for that. For the other libraries
  the headers do not, and clang removes such a test, because it takes the
  address of a function to be never 0: ask Gestalt instead. MPLibrary
  needs one more test: Apple's
  `MPLibraryIsLoaded` also calls `_MPIsFullyInitialized`, because the
  library can be loaded and yet be unusable. On PowerPC the
  headers give each Toolbox call the symbol `__imp_` and its name
  (`MAC_IMPORT`). Thus a program function with the same name, such as
  a Win32 `ShowWindow`, does not replace the Toolbox call. The linker
  sends `__imp_X` to the import `X`. If no library exports `X`, it
  sends it to the program's own `X`.
- `fatlink.py` merges the two: the PowerPC code in the data fork, named
  by `cfrg`, and the 68k code in CODE. A Power Mac runs the PowerPC
  code and a 68k Mac runs CODE.

Both linkers take archives (`.a`) and link only the members a program
needs. `codelink.py` lays out `.preinit_array`, `.init_array` and
`.fini_array` and defines the `__init_array_start`-style symbols that
the C library walks, so static constructors run on 68k. On PowerPC,
clang names each object's constructors and destructors as AIX does
(`__sinit` and `__sterm` functions, with the priority in the name), and
`peflink.py` puts them in the same tables, in priority order. A csect
named `.preinit_array...`, `.init_array...` or `.fini_array...` (pointers
that a program puts there itself, as in ELF) is part of its table on
PowerPC too, ordered among the `__sinit` and `__sterm` functions as
`codelink.py` orders the same sections: `.init_array.N` by N, an
unnumbered one at the default priority. Both put a section whose name
only begins with the table's (`.fini_array_onexit`, where picolibc had
the one word that names its atexit runner until December 2026; it is in
`.fini_array` now) at the end of the destructor table, where a GNU
linker script puts it. A table section goes in the data even when it is
read-only, as that word is. The order is the same as lld's `pef-ld` and `code-ld`. Not done
yet in them: shared libraries (exports), and pattern-compressed PEF
data.

## The runtime library

clang calls helper functions for what the CPU cannot do in a few
instructions: on the 68000, 32-bit multiply and divide (`__mulsi3`,
`__udivsi3`, ...), and on both CPUs 64-bit divide, soft float on 68k
(`__adddf3`, ...), conversions, and `memcpy` and `memset` for structure
copies. `runtime/build.sh` builds them into `libmacrt.a` for each CPU,
from compiler-rt's builtins and `runtime/string.c` (the `mem*` functions
and the common `str*` ones):

```sh
CLANG=path/to/clang LLVM_SRC=path/to/clang-retro/llvm runtime/build.sh
```

It writes `lib/m68k/libmacrt.a` and `lib/ppc/libmacrt.a`, which
`tools/macapp.py` links when they are there (`--no-runtime` leaves them
out). Without the C library below, declare the `<string.h>` functions
you use yourself, as `tests/runtime.c` does. Soft float is large on 68k
and counts towards the 32 KB limit: `tests/runtime.c`, which uses float
and double arithmetic and conversions, links to 20 KB.

On 68k, the `float` helpers (`__addsf3`, `__mulsf3`, `__divsf3`, the
comparisons and the `int` conversions) are in 68000 assembly in
`runtime/softfloat-m68k.S`. They are 1.3 to 8 times faster than the
helpers of compiler-rt. See [docs/softfloat.md](softfloat.md).

`tests/runtime.c` checks each helper, and `tests/fixmath.c` the FixMath
glue; `tests/run.sh` runs their 68k builds as a 68000 and a 68020 in
`tools/sim68k.py`. It also builds `tests/runtime.c` with `-mcpu=68020`
and runs it on a 68020. This build checks the 32-bit divides `divs.l` and
`divu.l`. A clang before clang-retro/llvm commit f430c45 encodes these
divides incorrectly. Then the divide writes the remainder to `d0`, and
the `hms` check fails.

## The C library

`runtime/build-libc.sh` builds [picolibc](https://github.com/clang-retro/picolibc)
(stdio, stdlib, string, math, setjmp, ...) for both CPUs, and the Mac
layer under it in `runtime/libc/`:

```sh
CLANG=path/to/clang PICOLIBC_SRC=path/to/clang-retro/picolibc runtime/build-libc.sh
```

It needs meson and ninja, and writes `lib/include` (picolibc's
headers) and `lib/m68k` and `lib/ppc` (`libc.a`, `libmacos.a` and `libmacconsole.a`).
When they are there, `tools/macapp.py` compiles against those headers,
links both archives before `libmacrt.a`, and starts the program at
`__crt_main`, which runs the static constructors and calls
`exit(main(argc, argv))` with the application's name as `argv[0]`;
`--no-libc` leaves the C library out. The Mac layer gives picolibc:

- files over the File Manager: `open`, `read`, `write`, `lseek`,
  `close`, `unlink` and `rename` (into another folder too, with
  `PBCatMove`, on the same volume). Paths are POSIX (`a/b` is `:a:b`
  under the application's folder, `/Disk/a` is `Disk:a`, `..` is the
  parent; `/usr` and the like can be folders too, see "The Unix root" in
  `docs/posix.md`); a name with no `/` is used as a Mac path as it is. New files
  are `TEXT`/`ttxt` (set the globals `_ftype` and `_fcreator` to
  change that). Data is not converted: write `\r` for Mac line ends.
- file information and folders over the catalog calls: `stat`,
  `lstat` (the same as `stat`), `fstat`, `ftruncate`, `utime`, `mkdir`,
  `rmdir`, `opendir`, `readdir`, `rewinddir`, `closedir` and `getcwd`.
  A folder is `S_IFDIR` and a file is `S_IFREG`, with the size of its
  data fork. A locked file has no write permission. The times are UTC.
  `getcwd` gives `/Volume/folder`.
- other POSIX functions for programs from Unix: `dup`, `fcntl`,
  `pread`, `pwrite`, `fsync`, `access`, `chmod`, `chdir`, `realpath`,
  `mmap` (over the heap), `shm_open`, `poll`, `select`, `pipe`,
  `uname`, `dlopen` and more. Functions for processes and terminals
  fail with the usual error. See docs/posix.md.
- BSD sockets: TCP and UDP over MacTCP (or Open Transport's MacTCP
  driver), names from the MacTCP resolver (`getaddrinfo`,
  `gethostbyname`), and `AF_UNIX` sockets and named pipes (`mkfifo`)
  between programs over the PPC Toolbox. See docs/network.md.
- Open Transport (`OpenTransport.h`, `OpenTransportProviders.h`): on
  PowerPC over Mac OS's Open Transport, on 68k over Apple's 68k
  libraries (through the Shared Library Manager) or over MacTCP. Also the
  MacTCP TCP and UDP blocks (`MacTCP.h`) and the name resolver
  (`AddressXlation.h`). See docs/opentransport.md.
- The Shared Library Manager client on 68k (`LibraryManager.h`): load
  an ASLM library and call its functions. See docs/aslm.md.
- OpenGL on PowerPC: `GL/gl.h` (OpenGL 1.2 and Apple's extensions),
  `GL/glu.h` and `AGL/agl.h`, imported weakly from Apple's
  `OpenGLLibrary` and `OpenGLUtility`. See docs/opengl.md.
- QuickDraw 3D on PowerPC: `extras/quesa/build.sh` builds Quesa, the
  open-source QuickDraw 3D over OpenGL, as a static library, with the
  `QD3D*.h` header names. See docs/quesa.md.
- `CarbonAccessors.h`: Carbon's accessor functions (`GetPortBounds`,
  `GetWindowFromPort`, `GetMenuID` and others) as inline functions for
  programs that are not Carbon programs, as Apple's CarbonAccessors.o.
- POSIX threads (`pthread.h`): mutexes, condition variables, keys and
  `pthread_once`, and `sched_yield`, `nanosleep`, `usleep` and
  `clock_gettime`. On a PowerPC Mac with Multiprocessing Services 2.0
  or later (Mac OS 8.6 and later) a thread is a preemptive MP task (MP
  mode, `runtime/libc/mp.c`), unless the program asks for cooperative
  threads; elsewhere it is a cooperative Thread Manager thread. In MP
  mode a task makes its own File Manager calls where Gestalt says they
  are MP-safe, and its own TCP and UDP (`AF_INET`) calls where the
  Device Manager and deferred tasks are (both on Mac OS 9); only the
  main thread calls the Toolbox and the Memory
  Manager, so the other calls of a task (the console, pipes, `chdir`,
  the resolver, `exit`) are made for it by the main thread at its next
  wait. picolibc's `FILE` streams have locks on PowerPC, so threads may
  share a `FILE`. The C++ library uses the threads for `std::thread`
  and `std::mutex`. See docs/threads.md.
- `stdout` and `stderr` written to the file "*App* Output" in the
  application's folder, with `\n` turned into `\r`, so SimpleText opens
  it. `stdin` reads the file "*App* Input" there, with `\r` turned into
  `\n`, and is at end of file when there is none. A program can define
  `__mac_console_read` (and `__mac_console_write` and
  `__mac_console_close`) itself to read and write elsewhere.
- with `tools/macapp.py --console window`, a console window instead:
  `stdout` and `stderr` show in a window in Monaco 9 that opens on the
  first output or input, wraps at its width and scrolls up when full,
  has a blinking cursor while the program reads, follows the escape
  sequences that move the cursor and clear (`ESC [ H`, `ESC [ 2J`),
  and `stdin` reads the lines typed into it (Delete takes back a
  character; Command-D, Command-period or the close box is the end of
  input). Reading first flushes `stdout`, so a prompt with no newline
  shows. The window initializes the Toolbox when it opens, unless the
  program sets `_console_toolbox` to 0 first because it has done that
  itself. When the program ends, the window stays until a key is
  pressed or it is clicked. After a click in its close box it goes at once.
- with the host agent (the system extension "Rust Host Agent", driver
  `.RDbg`, built by `agent/` of github.com/mac-toolbox-rs/toolchain,
  which ships it as `share/classic-mac/agent.bin`) installed and a
  computer on the modem port answering at start-up, `stdout`, `stderr`
  and `stdin` go to that computer instead, and so does the exit status
  (`runtime/libc/hostcon.c`; that computer's side is the runner
  `mac-run.py`, a prototype not yet published). Without the agent or the host, the console is the file or the
  window as above. The driver calls are made by the main task: an MP
  task's console calls and `exit` reach it through the main thread, and
  the status is sent once, after the exit hooks.
- `malloc`, `calloc`, `realloc`, `free`, `aligned_alloc`,
  `posix_memalign` and `memalign` from a pool (`runtime/libc/pool.c`):
  one block of the application heap, the heap's first, taken at
  start-up and kept to the end. Blocks are 8-byte aligned. Past the
  pool, `malloc` takes temporary memory (`TempNewHandle`, System 7 and
  later; at most `overflow_max`, by default half of what was free at
  launch, and only while an eighth (at least 1 MB) is left for other
  programs). Only without temporary memory (the Plus, System 6) does it
  take chunks of the application heap: locked handles moved to the
  heap's top, and only while the heap keeps the Toolbox's reserve.
  Chunks go back when they are empty. A block of 64 KB or more that
  would take the pool below its low-water mark gets a block of its own
  outside the pool. An MP task cannot call the Memory Manager: when
  neither the pool nor a chunk has room it waits, blocked on its MP
  semaphore, until the main thread has added memory, and then gets its
  block. The main thread serves the waiting tasks at each wait it makes
  inside the library (a lock, a condition variable, join, sleep,
  `sched_yield`, a socket, reading the console) and at each wait of the
  framework's event loop (`WaitNextEvent`, which the library patches in
  MP mode, as below; the loop calls `sched_yield` only for cooperative
  threads). A task
  that starts to wait wakes the main thread, so an event loop asleep in
  `WaitNextEvent` serves it at once rather than when its sleep ends. The
  same wake serves a task's request and a thread start the main thread
  must make: one `WakeUpProcess` per turn of the main thread however many
  tasks ask, made by a small task of the library's own (the waker), so
  that the asking task is not held in it. In MP mode the library also patches `GetNextEvent`
  and `WaitNextEvent` (patches of the application's own), and serves the
  tasks there: an event loop that calls only the Toolbox, `ModalDialog`,
  alerts and Standard File dialogs serve waiting tasks, routed calls and
  thread starts within milliseconds. A main thread that computes, or
  tracks the mouse in a loop of its own without an event call (a
  `StillDown` loop), holds the waiting tasks until it next waits;
  `MenuSelect` and `DragWindow` make event calls while they track on
  Mac OS 9, and serve them. A `free` on another thread while a task waits hands the
  memory to the waiter at once. The task gets `ENOMEM` (Rust: an
  allocation failure) only when no memory can be had: at once with
  `MEMC_NO_OVERFLOW` or a request larger than `overflow_max`; after the
  wait when the main thread found none (temporary memory used up,
  `overflow_max` reached). Measured on Mac OS 9 in QEMU (`pool.c` has the
  runs): a waiting call returns after a median of about 0.2 ms when the
  main thread sleeps in `WaitNextEvent` (15 or 120 ticks) with no other
  thread busy, and of about 45 ms beside one compute-bound thread and 40
  to 95 ms beside four, which take most of the processor. To make waits
  rare, the main thread keeps free
  memory ahead of the tasks, in `pthread_create` before a thread starts
  and at each wait: the low-water mark (an eighth of the pool, at least
  64 KB), raised to 512 KB for each running MP thread plus 64 KB, or to
  twice the largest block a task asked for in the last 3 seconds (at
  most half of `overflow_max`), and one free block holds 256 KB or that
  request. This headroom is temporary memory, held
  while the threads run. `__mac_pool_wait_info` counts the waits.

  The plan (`<macmem.h>`, `struct __mac_memory_config`): the pool, the
  least pool, the heap kept for the Toolbox, the threads and their
  stacks, the Thread Manager proxies (PowerPC MP) and `overflow_max`.
  Threads and proxies whose number the program gave (the linker sets
  `MEMC_THREADS_SET`, `MEMC_PROXIES_SET`) are made at start-up; the
  others when first needed, so a program that makes no thread keeps
  their room for the Toolbox. An MP worker whose stack is bigger than
  the default ends with its thread (MPLibrary reuses the stack), and
  idle workers beyond the declared number end (MP: after 2 s idle;
  cooperative: when their thread is joined), so their stacks go back to
  the heap. The plan's thread stack is the default stack of a thread
  only when the program declared its plan; otherwise it is 32 KB. A program may define the structure (Rust:
  `mac_toolbox_core::mac_memory!`); the SDK linkers resolve it with
  `--pool`, `--pool-min`, `--toolbox`, `--threads`, `--thread-stack`,
  `--proxies`, `--overflow-max` and `--mem-flags` (or `MAC_POOL`, ...),
  write the numbers back into it, and compute the SIZE resource from
  them. A size of 0 (pool, Toolbox heap, thread stack), given or in the
  structure, is the default, as the C library reads it; a count of 0 is
  0. A structure smaller than the 48 bytes of `macmem.h` (an older or
  hand-written definition) stops the link, since writing the plan back
  would overwrite what follows it (`macres.memory_plan`; lld's `pef-ld`
  and `code-ld` do the same; `tools/link/memory-vectors.json` holds
  its test vectors, `tools/link/check-memory-vectors.py` checks them).
  At start-up the C library fits the plan into the partition it got.
  When the partition is bigger than the plan needs, a program that
  declared its plan gives half of the extra to the pool; an undeclared
  one leaves it in the heap, for thread stacks and the Toolbox (on 68k
  its pool is 16 KB when there is temporary memory and at most an eighth
  of the heap when there is not). A new thread's stack (cooperative or
  MP) leaves the Toolbox reserve in the heap when the program declared
  its plan; otherwise stacks take the heap until the Thread Manager or
  MPLibrary has no room, as before. A
  program that declared its plan and got less than the least it needs
  shows an alert that says how much memory to give it in the Finder's
  Get Info window, and quits (`MEMC_NO_ALERT`: it shrinks the pool
  instead). `tools/meminfo.py` shows a program's SIZE and plan, and
  `__mac_memory_info` the pool's use at run time (`MEMC_REPORT`,
  or the environment variable `MAC_MEMORY_REPORT`, writes it to `stderr`
  at exit). `__mac_temp_alloc` and `__mac_temp_free` give
  a locked block of temporary memory outside the pool.
- `time`, `gettimeofday` and `ftime` from `GetDateTime`, in UTC: the first call
  reads the time zone set in the Map control panel (`ReadLocation`)
  and, unless the environment has been set, sets `TZ` to that offset,
  so `localtime` gives the Mac's local time. The Mac knows no daylight
  saving rules, so times in the other season are an hour off.
- a fine clock for `CLOCK_MONOTONIC`, `std::chrono::steady_clock`,
  `nanosleep` and `usleep`, and the fractions of a second of
  `gettimeofday`: `UpTime`, `Microseconds` or, on System 6,
  `TickCount`. See docs/posix.md.
- `getentropy`, for `arc4random` and `std::random_device`, from the
  jitter of the fine clock and the state of the Mac, mixed with SHA-256.
  See docs/posix.md.
- `exit` and `_exit` through `ExitToShell`. `exit` runs, on the main
  thread whichever thread calls it, the functions given to `atexit`,
  `on_exit` and `__cxa_atexit` (the last registered first; the list
  is the C library's own, so it does not depend on the linker, and it
  grows: a large C++ program has hundreds of entries; C++ static destructors are on it, on both CPUs), then the
  destructor table, last entry first (the functions with
  `__attribute__((destructor))`: those without a priority, then from the
  highest priority number to the lowest), then flushes each `FILE` that
  is still open (picolibc's `stdio-exit-flush`), then closes the sockets
  and the console. `tests/exit.c` checks this order.
  A hook that calls `exit` does not stop the hooks not yet run; each
  runs once. In MP mode a task's `exit` is
  made by the main thread at its next wait in the library or in an
  event call (`WaitNextEvent`, `GetNextEvent`, so also inside a modal
  dialog); a main thread that computes runs it when it next waits.
  A second task that calls `exit` blocks until the program is gone.
- `errno` from File Manager and Memory Manager errors.

picolibc is built without debug information, since clang crashes writing it for XCOFF. The C library is
large next to 32 KB: `tests/libc.c`, which uses stdio, `strtod`, `qsort`
and `localtime`, links to about 54 KB of 68k code, so `tools/macapp.py`
builds it with `-mcmodel=large`.

`tests/libc.c` checks it; `tests/run.sh` runs its 68k build as a 68000
and a 68020 in `tools/sim68k.py --os`, and its PowerPC build in
`tools/simppc.py`; it runs `tests/console.c` with the console window in
both too, typing a line into it.

## C++

The SDK compiles and links C++ for 68k and PowerPC: exceptions, RTTI,
static constructors and destructors, and a C++ library built on the C
library. The default library is LLVM's libc++, and C++ sources compile
as C++26. GCC's libstdc++ 15.2 is also available (`--stdlib
libstdc++`). `runtime/build-libcxx.sh` and `runtime/build-libstdcxx.sh`
build the libraries, and `tools/macapp.py` links one when a source is
C++. See [docs/cxx.md](cxx.md).

## Testing

- `tools/sim68k.py App.bin` runs a 68k application on a 68k CPU
  emulator (the `unicorn` Python package) and prints each Toolbox trap
  it makes, with its arguments. Only a few traps are faked, so it checks
  code generation, relocation and stack balance for small programs, not
  drawing. `--os` fakes the Memory Manager and the File Manager's
  parameter-block calls with the files kept in memory, a PowerBook's
  `_PMgrOp`, the Sound Driver (an asynchronous write ends at the next
  trap, which first runs its completion routine as an interrupt would)
  and `ReadLocation` (a Mac in UTC-8), the HFS catalog calls
  (`PBGetCatInfo`, `PBSetCatInfo`, `PBDirCreate`, `PBGetFCBInfo` and
  `PBCatMove`, folders being the prefixes of the file names), and the
  Thread Manager's cooperative threads; `--files`
  prints the files the program left, and `--input TEXT` gives the C
  library's `stdin` that text. `--keys TEXT` gives a console window
  that text as key presses, then Command-period; the window's drawing
  calls are faked and `DrawText` prints the text drawn.
- `tools/simppc.py App.bin` runs a PowerPC application on a PowerPC CPU
  emulator (`unicorn` too): it loads the PEF container, applies its
  relocations, and gives each imported InterfaceLib function a fake
  built on `sim68k.py`'s (the Memory Manager, the File Manager,
  `ReadLocation`, `DrawString`, `ExitToShell`, the console window's
  calls, with `--keys` too, ThreadsLib, the Code Fragment Manager's
  `GetSharedLibrary` and `FindSymbol`, and a fake OpenGL in
  `tools/fakegl.py`). A program that calls
  any other import stops there. `tests/run.sh` runs the runtime, glue,
  C library, thread, socket, OpenGL and Quesa tests in it.
- Mac OS has no exit status. The C library's `_exit` writes the status
  to `ApplScratch` (`0x0A78`) before it calls `ExitToShell`. Mac OS
  ignores this value. With `--exit-status`, `sim68k.py` and `simppc.py`
  exit with this status (the low 8 bits), as a process on Unix does. A
  failed `assert` gives 134. Test harnesses use this option, for example
  the libc++ test suite in clang-retro/llvm.
- `tools/mame/` boots Apple's System disks in MAME (Systems 0.1 to 7.1)
  with an application in place of the Finder: `mkroms.py` makes ROM sets
  from dumps you own, `matrix.py App.bin OUTDIR` boots every System and
  screenshots each one, `harddisk.sh` boots System 7 from a hard disk
  image, `mfs.py` reads and writes the MFS 400K disks of Systems 0.1 to
  2.0, `dc42.py` converts DiskCopy 4.2 images, and `crashdump.lua`
  writes the registers when an application crashes.
- `tools/qemu/boot-q800.sh` boots System 7.6.1 or Mac OS 8.1 on QEMU's
  `q800` from a copy of the install CD with the application on it (you
  supply a Quadra 800 ROM image). `tools/qemu/boot.sh` boots Mac OS 9 on
  QEMU's `mac99` with a transfer disk. Mac OS 9.2.1 booted from its
  install CD (`-boot d`) does not mount a disk that `hformat` made,
  since it has no partition map; put that image in the second CD drive
  instead, from the monitor: `change ide1-cd0 xfer.img raw`. And `tools/qemu/mon.py` takes
  screenshots and clicks through the QEMU monitor. `tools/qemu/nettest.py`
  runs a network test on Mac OS in QEMU and collects its report (see
  docs/opentransport.md).
- For PowerPC on Mac OS 8.1 and earlier, use SheepShaver with an
  OldWorld ROM image (such as the beige G3's), with the install CD
  attached as a CD-ROM.
