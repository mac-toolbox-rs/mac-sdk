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
  is (Mac OS 9). The system runs a thread's file call, and the network
  driver's work for a socket call, on the main thread's processor time
  (in the blue task), so threads that make these calls back to back
  would stop the main thread for as long as they go on (four threads
  that connect and close without a pause kept it from a 2 s `usleep` for
  more than 450 s). The threads pace their file and socket calls
  instead:
  - they make their file calls one at a time, so the main thread waits
    behind one call at most;
  - while the main thread waits in the library (a lock, a join, a sleep,
    I/O) or sleeps in `WaitNextEvent`, the calls follow each other at
    once;
  - while the main thread runs its own code (it computes, draws or
    handles an event), the file calls may take half of the time, in
    runs of 10 ms at most, so the main thread keeps the other half and
    the file I/O goes on at half its rate or less; a quarter, in runs of
    3 ms, while it runs an event loop (it made an event call in the last
    second), so that the loop keeps three quarters; a socket call counts
    as 5 ms of that share (the driver's work, which the library cannot
    measure), and a read (`recv`, the start of a TCP or UDP read) as
    1 ms while the main thread computes outside an event loop (two
    threads' 400 echo round trips beside a main thread that computed 8 s
    took 0.8 to 1.1 s, against the whole 8 s at 5 ms);
  - while the main thread has been stuck in one of its waits in the
    library or in an event call for 30 ms, a thread starts no new socket
    call (2 s at most);
  - while the main thread makes a file call of its own, opens the TCP
    driver or makes socket streams, or runs a thread's request, they
    start no new call (2 s at most);
  - a thread reads and writes a file in pieces of 128 KB, so that no
    single call keeps the main thread for long (an append stays one
    call).

  The threads' tasks have the weight 25 (`MPSetTaskWeight`; the main
  task has 100): while the main thread runs, it gets 4 times the share
  of a thread that computes; while it waits or sleeps the threads get
  all of the processor. A program that defines `__mac_thread_config`
  with `MAC_THREAD_CONFIG_EQUAL_WEIGHT` keeps the weight 100.

  Measured on Mac OS 9.2.1 in QEMU (one processor), with the runner's
  RAM snapshots off: the `stress_window` example (two file threads, two
  TCP threads) has a longest gap between two turns of its event loop of
  0.19 to 0.23 s (0.1 to 0.2 s with the file calls routed to the main
  thread; 0.8 to 1.5 s before the pacing). A main thread that waits in
  `usleep` or `WaitNextEvent` while a thread makes file calls back to
  back turns at least every 60 ms; one that computes, every 40 ms.
  Twelve threads of file calls beside a main thread that computes all
  the while (test fmstress) end in about 60 s (40 s unpaced, while the
  main thread got no turn at all; 57 s with the calls routed).

  An event loop needs no `sched_yield` for these threads: they run
  while it computes and while it sleeps. A `sched_yield` (`MPYield`) of
  the main thread waits out the time slices of the threads that compute,
  10 to 73 ms a call with two of them: with one in each pass, the
  e2e_window test's loop made its first idle call 0.57 to 0.79 s after
  starting its 10 threads, without it 0.25 to 0.45 s. mac-toolbox-rs's
  loops make it only for cooperative threads.
- The main thread makes the thread's other calls for it (the console,
  pipes, `chdir`, the resolver, `exit`, and the list in
  [posix.md](posix.md#calls-from-preemptive-threads)). It makes them at
  its next wait in the library (a lock, a join, a sleep, `sched_yield`,
  I/O) and inside `WaitNextEvent` and `GetNextEvent`, which the library
  patches in MP mode: an event loop of the program's own, `ModalDialog`,
  an alert or a Standard File dialog serves the threads too. A thread
  that leaves such work wakes a main thread asleep in `WaitNextEvent`.
  On Mac OS 9 `MenuSelect` and `DragWindow` make event calls
  while they track the mouse, and serve the threads too. A main thread
  that computes, or tracks the mouse in a loop without an event call (a
  `StillDown` loop), holds that work until it next waits.
- Only the main thread may call the Toolbox and the Memory Manager. A
  program that does not call them may have its `main` in such a task too
  ([posix.md](posix.md), Multitasking).
- A thread's MP task is kept when the thread ends and runs the next
  thread (a worker); a worker whose stack is bigger than the default
  ends instead. Workers are made when first needed, or at start-up when
  the program declared its threads in its memory plan. A worker that
  has been idle for 2 s ends when there are more idle workers than the
  program declared, so their stacks go back to the heap.
- A thread's `pthread_create` takes an idle worker when there is one.
  Otherwise the main thread must make the new thread's task, and the
  creating thread waits for its answer: `EAGAIN` when the heap has no
  room for the stack (as a `pthread_create` of the main thread), never a
  thread that cannot start. A program that declared its threads in its
  memory plan does not wait: while every worker is busy the main thread
  keeps room for one more stack of the default size, a thread's create
  takes it and returns at once, and the new thread starts at the main
  thread's next wait (created during a 3 s computation of the main
  thread: returned in 1 ms, started 2 ms after it; test pspawn). That
  room goes back to the heap once a worker is idle or no thread runs,
  and the main thread's own create uses it when the heap has no other.
- A thread that unlocks a mutex the main thread waits for hands it to
  the main thread, so the main thread does not wait behind threads that
  take the mutex again at once (the exit's flush of the `FILE` streams
  takes each stream's lock this way).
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
- `pthread_kill`: Mac OS cannot interrupt a thread, so the handler runs when
  the thread itself comes to its next `read` or `write`, or while it waits in
  `nanosleep`, in `poll`, or for a pipe, a terminal or a file lock. That wait
  then ends with `EINTR`.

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
- The default stack of a new thread is 32 KB, or the memory plan's
  thread stack when the program declared its threads in its plan (see
  building.md). Use `pthread_attr_setstacksize` for a larger or smaller
  stack (16 KB at least for an MP thread). Rust's std asks for 64 KB.
- A cooperative thread's worker (68k) also stays when its thread ends;
  the idle ones beyond those the program declared end when a thread is
  joined, or at the next wait after a detached thread ended.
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

- AltiVec: Mac OS saves a task's vector registers only when its VRSAVE
  register marks them. The library marks all of them for the main thread and
  for each MP thread, so code that does not keep VRSAVE (Rust's) works too.
  `tests/vectors.c` checks it, on a Mac or in QEMU.

## Tests

`tests/thread.c` checks the functions. `tests/run.sh` runs it in
`tools/sim68k.py --os` (as a 68000 and a 68020) and in
`tools/simppc.py`. The two simulators have a fake Thread Manager. It
keeps the registers of each thread that does not run, and runs the
ready threads in turn.
