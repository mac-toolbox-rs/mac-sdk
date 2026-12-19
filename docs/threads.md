# Threads

The C library has POSIX threads (`pthread.h`) for 68k and PowerPC. On
68k, and on PowerPC without Multiprocessing Services, they are
cooperative Thread Manager threads (`runtime/libc/thread.c`). On a
PowerPC Mac with Multiprocessing Services they are preemptive MP tasks
(MP mode, `runtime/libc/mp.c`): see [Preemptive threads](#preemptive-threads-powerpc).

## Requirements

- The Thread Manager. It is part of System 7.5 and later. For System 7.0
  to 7.1, install the Thread Manager extension.
- The library examines `Gestalt('thds')` before it uses the Thread
  Manager. Without the Thread Manager, `pthread_create` gives `EAGAIN`.
  The other functions operate as if only the main thread exists.
- On PowerPC, the application imports the Thread Manager calls from
  ThreadsLib. The import is weak, thus the application also starts on a
  System without ThreadsLib. The library uses the Gestalt bit
  `gestaltThreadsLibraryPresent` on PowerPC.

MP mode needs MPLibrary 2.0 or later (Mac OS 8.6 and later), loaded
and initialised, and DriverServicesLib's clock. The program imports
MPLibrary weakly, as ThreadsLib; [building.md](building.md) says how it
examines that the library is there. A program that defines
`__mac_thread_config` (`runtime/libc/mp.h`) with
`MAC_THREAD_CONFIG_COOPERATIVE` gets cooperative threads on PowerPC too,
and with `MAC_THREAD_CONFIG_NONE` no threads.

## How the cooperative threads run

The cooperative threads are `kCooperativeThread` threads. One thread runs at
a time. The running thread continues until it calls a function that
waits. Then the Thread Manager runs the next ready thread.

These functions can let other threads run:

| Function | When it lets other threads run |
| --- | --- |
| `pthread_join` | Until the thread ends |
| `pthread_mutex_lock`, `pthread_mutex_timedlock` | While another thread has the mutex |
| `pthread_cond_wait`, `pthread_cond_timedwait` | Until a signal |
| `pthread_exit` in the main thread | Until all other threads end |
| `pthread_once` | While another thread runs the function |
| `sched_yield` | One time |
| `nanosleep`, `usleep`, `sleep` | Until the time passes |

A thread that does not call these functions stops all other threads.
In a long loop, call `sched_yield`. The main thread is the application.
It must also call one of these functions, for example in its event loop,
to let the other threads run.

A new thread does not start immediately. It starts when the thread that
made it waits.

## Preemptive threads (PowerPC)

In MP mode each thread runs as an MP task, preemptively, beside the main
thread. Multiprocessing Services lets a task call only MP-safe services,
so the C library divides the work:

- A thread computes, locks, waits and allocates by itself. `malloc`
  takes from the C library's pool (see building.md); when the pool has
  no room the thread waits until the main thread adds memory.
- A thread makes its own file calls where the File Manager is MP-safe
  (Mac OS 9) and its own `AF_INET` socket calls where the Device Manager
  is (Mac OS 9). Its file calls run while the main thread computes.
  The main thread's own disk work waits behind them, though: while two
  threads write and read files as fast as they can, an event loop can
  get no turn until they stop. In the `stress_window` example (two file
  threads, two TCP threads, about 1 s of work) the loop's longest gap
  was 0.8 to 1.5 s in most runs, against 0.1 to 0.2 s with the file
  calls routed to the main thread (`MAC_THREAD_CONFIG_ROUTED_FILES`).
  One cause measured: the first socket opens the TCP driver on the main
  thread, which took 0.3 to 0.8 s instead of 25 ms behind the file calls.
- The main thread makes the thread's other calls for it (the console,
  pipes, `chdir`, the resolver, `exit`, and the list in
  [posix.md](posix.md#calls-from-preemptive-threads)). It makes them at
  its next wait in the library (a lock, a join, a sleep, `sched_yield`,
  I/O) and inside `WaitNextEvent` and `GetNextEvent`, which the library
  patches in MP mode: an event loop of the program's own, `ModalDialog`,
  an alert or a Standard File dialog serves the threads too. A thread
  that leaves such work wakes a main thread asleep in `WaitNextEvent`.
  A main thread that computes, or tracks the mouse (`MenuSelect`,
  `DragWindow`, `TrackControl`), holds that work until it next waits.
- Only the main thread may call the Toolbox and the Memory Manager.
- A thread's MP task is kept when the thread ends and runs the next
  thread (a worker); a worker whose stack is bigger than the default
  ends instead. Workers are made when first needed, or at start-up when
  the program declared its threads in its memory plan.
- `exit` on a thread runs the exit hooks on the main thread (see
  building.md). `_exit` and `abort` on a thread end the program.
- A thread that ends with an exception (an access fault) ends the
  program with a report in the console.

## Functions

- Threads: `pthread_create`, `pthread_join`, `pthread_detach`,
  `pthread_exit`, `pthread_self`, `pthread_equal`.
- Thread attributes: `pthread_attr_init`, `pthread_attr_destroy`,
  `pthread_attr_setdetachstate`, `pthread_attr_getdetachstate`,
  `pthread_attr_setstacksize`, `pthread_attr_getstacksize`.
- Mutexes: `pthread_mutex_init`, `pthread_mutex_destroy`,
  `pthread_mutex_lock`, `pthread_mutex_trylock`,
  `pthread_mutex_timedlock`, `pthread_mutex_unlock`, and the attributes
  `pthread_mutexattr_init`, `pthread_mutexattr_destroy`,
  `pthread_mutexattr_settype`, `pthread_mutexattr_gettype`. The types
  are `PTHREAD_MUTEX_NORMAL`, `PTHREAD_MUTEX_RECURSIVE` and
  `PTHREAD_MUTEX_ERRORCHECK`.
- Condition variables: `pthread_cond_init`, `pthread_cond_destroy`,
  `pthread_cond_wait`, `pthread_cond_timedwait`, `pthread_cond_signal`,
  `pthread_cond_broadcast`, `pthread_condattr_init`,
  `pthread_condattr_destroy`.
- Values for each thread: `pthread_key_create`, `pthread_key_delete`,
  `pthread_getspecific`, `pthread_setspecific`. There are up to 1024 keys
  (`PTHREAD_KEYS_MAX`); the tables grow as keys are made and set, so a
  program pays only for the keys it uses (Rust's std takes one key per
  `thread_local!`). The destructors run when a thread ends.
- The first `pthread_create` calls `MaxApplZone`: the Memory Manager does not
  grow the application heap while a thread's stack is the current stack, so
  without it a thread could only use the heap's free space at that moment.
- `pthread_once`.
- `sched_yield`, `nanosleep`, `usleep` and `clock_gettime`.

## Thread-local variables

C (`_Thread_local`, `thread_local`) and C++ (`thread_local`) programs
can declare thread-local variables. The CPUs of the classic Mac OS have
no thread pointer. Thus clang uses emulated TLS for these targets: each
access calls `__emutls_get_address` (`runtime/libc/emutls.c`).

- Each thread gets its own copy of a variable at its first access. The
  copy starts with the initial value of the variable.
- The copies of a thread are released when the thread ends.
- An access is a function call. Thus keep the address of a thread-local
  variable in a local variable when a loop uses it frequently.
- If there is no memory for a copy, `__emutls_get_address` gives
  `NULL`, and the program fails at the access.

clang selects emulated TLS for these targets since clang-retro/llvm
#57. An older clang needs the option `-femulated-tls`, and on PowerPC it
cannot compile thread-local variables.

## Limits

- A thread that locks a normal mutex again gets `EDEADLK`. It does not
  wait for ever.
- `pthread_cond_signal` wakes all threads that wait on the condition
  variable, the same as `pthread_cond_broadcast`. POSIX permits this.
  Always examine the condition again after the wait.
- The default stack of a new thread is 32 KB for a cooperative thread
  and the memory plan's thread stack (64 KB unless the program gave
  another) for an MP thread. Use `pthread_attr_setstacksize` for a
  larger or smaller stack (16 KB at least for an MP thread).
- With cooperative threads `errno` is one variable for all threads; the
  functions that wait keep its value across a switch to another thread.
  An MP thread has its own `errno`.
- `CLOCK_REALTIME`, `CLOCK_MONOTONIC` and the sleep functions use the
  fine clock, which steps in microseconds (in ticks, 60 each second, on
  System 6). See [Clocks](posix.md#clocks).
- There are no thread priorities and no read-write locks. A thread
  cannot be cancelled: `pthread_cancel` gives `ENOTSUP`.
- picolibc's `FILE` streams have a lock each on PowerPC (`flockfile`
  works), so threads may share a `FILE`. On 68k the threads are
  cooperative and need none.
- The C++ libraries (libc++ and libstdc++) use these threads (thread
  model `posix`). Thus every C++ program contains the thread functions;
  they call the Thread Manager only when the program makes a thread.
- The atomic operations that the CPU cannot do (all of them on the
  68000, 8-byte ones on PowerPC) are functions in the runtime library
  (`runtime/atomic.c`). They are atomic between threads (on PowerPC
  they hold a spin lock, so also between MP tasks), but not with
  respect to interrupt code such as completion routines.

## Tests

`tests/thread.c` checks the functions. `tests/run.sh` runs it in
`tools/sim68k.py --os` (as a 68000 and a 68020) and in
`tools/simppc.py`. The two simulators have a fake Thread Manager. It
keeps the registers of each thread that does not run, and runs the
ready threads in turn.
