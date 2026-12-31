/* Sockets: the BSD socket calls, and AF_INET sockets over MacTCP.
 *
 * MacTCP is the .IPP driver of System 7. Open Transport gives the same
 * driver, so the calls work up to Mac OS 9. Each call is a control call
 * that this file makes asynchronously; while it waits, the other
 * threads and programs run (__mac_wait).
 *
 * A MacTCP TCP stream holds one connection. A listening socket keeps
 * some streams waiting on its port (up to the backlog, at most 8, and 4
 * on 68k);
 * accept takes a stream that has a connection and puts a new stream in
 * its place. A UDP socket is one UDP stream with one read in progress.
 *
 * MP mode with __mac_mp_net (PowerPC, Mac OS 9; mp.h): the threads make
 * their own socket calls, and no wait for the network needs the main thread
 * to do anything for it (no request, no lock the main thread holds), so
 * there is no cycle through the main thread. Three things are still the main
 * thread's, at its waits in the library: the first opening of the .IPP
 * driver; making the spare TCP streams that tasks take (spare_take; see
 * "Stalls"); and a TCPCreate that a task has tried for about 50 ms
 * (new_stream) or a udpCreate it has tried for about 200 ms (create_code),
 * which happens only when the spares have run out and Open Transport has no
 * memory for the task's own call.
 *  - Short calls (TCPCreate, TCPRelease, TCPAbort, TCPStatus, TCPSend,
 *    udpCreate, udpWrite, ...) are synchronous control calls, which a task
 *    may make itself (gestaltMPDeviceManager); the main thread makes them
 *    asynchronously and polls, as before.
 *  - The calls that wait for the network (TCPRcv, TCPPassiveOpen,
 *    TCPActiveOpen, TCPClose, udpRead) are asynchronous, with a completion
 *    routine; a task starts them from a deferred task (DTInstall, MP-safe
 *    from Mac OS 9.0; MacTCP's asynchronous calls may be made at interrupt
 *    time). The completion routine wakes the tasks that wait on the socket:
 *    each puts its MP semaphore in the socket's watch slots and sleeps on
 *    it (MPSignalSemaphore is interrupt-safe). Time-outs are the
 *    semaphore wait's.
 *  - A connected TCP socket keeps one TCPRcv in progress into its own
 *    buffer while a reader wants data; its completion is "data is there".
 *  - shutdown(SHUT_RD), shutdown of a listener and close wake the waiters
 *    themselves (and TCPAbort ends the calls in progress); a socket whose
 *    last descriptor is closed under a call stays until that call has come
 *    back (fd.c), and its memory stays while a call of the driver is in
 *    progress.
 * Stalls (Mac OS 9.2.1 under QEMU 10, Open Transport 2.7.8's MacTCP; test
 * mpnet and the probes hsprobe, otprobe, tmprobe, crprobe). Two kinds of
 * wait of a task could end late while the main thread computed. Neither is
 * a wait for the main thread, and only the second was this library's.
 *  - The first data of a connection, late (mpnet F: the host's greeting 0.9
 *    to 5.1 s after the connect in 8 of 13 runs). The host sends its greeting
 *    when the handshake is complete, and Open Transport sometimes sends the
 *    handshake's last ACK late, by 0.1 to about 6 s, under QEMU's default
 *    TCG. That is not the library's: it happens with no MP task at all (the
 *    main thread's own TCPActiveOpen: 13 of 48 handshakes after an idle gap),
 *    through native Open Transport endpoints too (5 of 24), whatever the main
 *    thread does meanwhile (EventAvail, SystemTask, WaitNextEvent or OTIdle
 *    in its loop), for a synchronous or an asynchronous open from a task, a
 *    deferred task or the main thread alike, and never under QEMU -icount
 *    (0 of 74). The late ACK leaves with the next of Open Transport's own
 *    timer-driven sends (for about 6 s after TCP/IP loads, the next ARP probe
 *    of its duplicate-address check: hence mpnet A's steady 0.9 s). A
 *    connection that sends first is not affected: the ACK rides on its data
 *    (mpnet S: data within 9 ms of the connect in 13 of 13 runs). The guest's
 *    own timers are late under TCG too: a 10 ms Time Manager task misses 0.3
 *    to 0.5 s about every 4.5 s, and MP time-outs (MPWaitOnSemaphore,
 *    MPDelayUntil) end up to 2.2 s late (mpnet's watchdog, 13 runs; once
 *    9.8 s), so a timed read or a poll may come back late by as much. Under
 *    QEMU -icount neither shows (mpnet A, F, H, H2: greetings in 12 ms,
 *    time-outs on time, 2 of 2 runs). Real hardware is not measured.
 *  - A task's TCPCreate failing (mpnet H2: accept making the listener's new
 *    stream got insufficientResources, -23009, for 200 ms, then create_code
 *    handed the call to the main thread, which was computing: the poll ended
 *    only after the compute. Before this change: creates failed in 5 of 5
 *    runs of mpnet, and H2 failed in 4 of them; after it, 0 failed creates
 *    and H2 passed, 8 of 8). A task's synchronous control call, and a
 *    deferred task's, runs at interrupt time, where Open Transport cannot
 *    grow its memory (TN1128: its pools grow only at system task time). Once
 *    a run had used up what it had, every create at interrupt time failed,
 *    TCP with any buffer and udpCreate alike. So the main thread grows Open
 *    Transport's memory when it opens the driver (prewarm), and makes the TCP
 *    streams that tasks take (the spares). A stream is not reused after its
 *    connection: a TCPActiveOpen on an aborted stream fails at once (probe
 *    reuse, 11 of 11).
 * A stall is not a deadlock: the waiting task holds no lock and has no
 * request with the main thread, and every wait of the main thread in the
 * library (__mac_mp_blue_poll: a lock, a join, a channel, a sleep) runs the
 * requests and calls EventAvail once a tick.
 *
 * Interrupt-level code here takes no lock and waits for nothing: it reads
 * the watch slots, signals semaphores, starts one call and clears a busy
 * word. The threads' locks (lk) are held only around memory changes and
 * the start of a call, never across a wait.
 *
 * AF_UNIX sockets, between programs on one Mac, are in unix.c.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <Devices.h>
#include <Events.h>
#include <Multiverse.h>
#include "macos.h"
#include "mp.h"
#if defined(__powerpc__)
#define NEW_WAIT() __mac_wait_over()
#else
#define NEW_WAIT() ((void)0)
#endif
#include "socket.h"
#include "proc.h"
#if defined(__powerpc__)
#include <MixedMode.h>
#include <Multiprocessing.h>
#include <OSUtils.h>
#endif

/* [0] TCP streams made and not yet released, [1] TCPCreate failures,
   [2] the last TCPCreate error, [3] streams left as they were (leaked),
   [4] for tests: so many more streams are not made (ENOBUFS). */
volatile long __mac_sock_streams[5];
#define TCP_BUFFER 16384      /* a TCP stream's receive buffer */
#define UDP_BUFFER 8192       /* a UDP stream's receive buffer */
#if defined(__powerpc__)
#define MAX_PENDING 8         /* streams that wait for connections */
#else
#define MAX_PENDING 4
#endif
#define SEGMENT 32768         /* the most bytes one TCPSend sends */
#define INBUF 8192            /* bytes taken from MacTCP but not read */
#define NWATCH 4

/* A parameter block whose call may be in progress. */
struct apb {
  union {
    TCPiopb t;
    UDPiopb u;
  } pb;                     /* first: the completion routine gets its address */
  struct sock *k;           /* whose waiters the completion wakes */
  volatile long busy;       /* with completions: 1 until the completion has run */
#if defined(__powerpc__)
  DeferredTask dt;          /* starts the call when a task makes it */
#endif
};

/* A TCP stream and its parameter block, for a call in progress. */
struct stream {
  StreamPtr s;
  char *buf;
  struct apb a;
};

#define OUTBUF 16384           /* bytes of sends that do not wait, not yet taken by the other end */
#define NSEND 8                /* such sends at once (MacTCP takes 64) */

/* With completions: the TCPSends of sends that do not wait, oldest first. */
struct sendq {
  struct apb a[NSEND];
  wdsEntry wds[NSEND][3];
  size_t len[NSEND];
  int first, count;             /* the calls in progress: a[first], and those after it */
  size_t at, used;              /* their bytes: used bytes of buf, a ring, up to at */
  char buf[OUTBUF];
};

struct inet {
  struct stream conn;               /* the connection, or none (s 0) */
  unsigned long long opening;       /* when its connect began */
  struct stream pend[MAX_PENDING];  /* a listener's waiting streams (s 0: none) */
  char taken[MAX_PENDING];          /* being accepted by a thread */
  int npend;
  unsigned long long again;         /* when relisten may try again (refill_clock) */
  struct apb closepb;               /* TCPClose after shutdown */
  int closing;
  struct apb rcv;                   /* with completions: the TCPRcv into in */
  int rcv_posted;
  int eof;                          /* the other end closed, or the connection is gone */
  char in[INBUF];                   /* bytes taken from MacTCP but not read: in[inoff..inlen) */
  size_t inoff, inlen;
  struct apb ur;                    /* the UDP read in progress */
  int reading;
  char *ubuf;
  StreamPtr us;
  volatile long lk;                 /* MP mode: the fields above */
  struct inet *next;                /* the live sockets (for exit) */
  struct sendq *out;                /* the sends that do not wait; NULL before the first */
  OSErr snd_err;                    /* how one ended: the next send tells it */
  int linger;                       /* LG_ (GLOCK) */
  unsigned long long linger_end;
  unsigned pass;                    /* linger_reap has looked at it */
  struct sock *k;
};

#if defined(__powerpc__)
#define LOCK(n) (__mac_mp ? __mac_ll_lock(&(n)->lk) : (void)0)
#define UNLOCK(n) (__mac_mp ? __mac_ll_unlock(&(n)->lk) : (void)0)
static volatile long glk;           /* bound[], the live list */
#define GLOCK() (__mac_mp ? __mac_ll_lock(&glk) : (void)0)
#define GUNLOCK() (__mac_mp ? __mac_ll_unlock(&glk) : (void)0)
#else
#define LOCK(n) ((void)0)
#define UNLOCK(n) ((void)0)
#define GLOCK() ((void)0)
#define GUNLOCK() ((void)0)
#endif

static unsigned long long now_us(void) { return __mac_microseconds(); }

/* A listener that has no waiting stream left tries to make one this often. */
#define REFILL_US 100000
/* Microseconds, for relisten. Without tasks they come from TickCount, which
   is cheap: every pass of a wait asks. */
static unsigned long long refill_clock(void) {
#if defined(__powerpc__)
  if (__mac_mp)
    return now_us();
#endif
  return TickCount() * 16667ULL;
}

/* The exit of the program (__mac_sock_exit) against the threads that still
   run. Every section that starts a call of the driver (start) or makes a
   stream (TCPCreate, udpCreate) is counted in net_busy, and is not entered
   once net_exiting is set: it fails instead (connectionTerminated, or
   ENETDOWN). Exit sets net_exiting first and then waits for net_busy to
   reach 0, so from then on no thread starts a call or makes a stream, and
   the sockets exit finds stay: a socket is unlisted and freed only under
   GLOCK while net_exiting is clear (inet_close), so one that exit listed
   under GLOCK is never freed. */
#if defined(__powerpc__)
static volatile long net_exiting;
static volatile long net_busy;
/* Back-off: a task that starts a driver call while another task's request
   has waited for the main thread more than OWED_US first sleeps BACKOFF_MS,
   up to BACKOFF_N times while that lasts, so that the main thread, starved
   by the driver's completions (mp.c, "owed"), gets time to run it. gxexit
   hung before its exit in 4 of 10 runs without it (with the asynchronous
   spares; 2 of 2 on the library before them), 0 of 6 with an unbounded
   back-off (runs T-1..6) and 0 of 11 with this one (G4-1..10, G4-x). Bounded,
   so that a main thread that computes (and owes a request meanwhile) slows
   the tasks' network calls by at most BACKOFF_N * BACKOFF_MS each, and does
   not stop them. */
#define OWED_US 20000
#define BACKOFF_MS 5
#define BACKOFF_N 4
unsigned long __mac_sock_backoffs;
static int net_enter_k(int read) {
  if (__mac_mp_on_task()) {
    int n;
    __mac_mp_pace(read ? 2 : 0); /* no turn: the driver's work comes later, at interrupt time */
    for (n = 0; n < BACKOFF_N && __mac_mp_main_owed_us() > OWED_US &&
                !__atomic_load_n(&net_exiting, __ATOMIC_SEQ_CST); n++) {
      AbsoluteTime when = AddDurationToAbsolute(BACKOFF_MS, UpTime());
      __mac_sock_backoffs++;
      MPDelayUntil(&when);
    }
  }
  __atomic_fetch_add(&net_busy, 1, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&net_exiting, __ATOMIC_SEQ_CST)) {
    __atomic_fetch_sub(&net_busy, 1, __ATOMIC_SEQ_CST);
    return 0;
  }
  return 1;
}
#define net_enter() net_enter_k(0)
static void net_leave(void) {
  __atomic_fetch_sub(&net_busy, 1, __ATOMIC_SEQ_CST);
}
#define EXITING() __atomic_load_n(&net_exiting, __ATOMIC_SEQ_CST)
#else
#define net_enter() 1
#define net_enter_k(r) 1
#define net_leave() ((void)0)
#define EXITING() 0
#endif

/* ------------------------------------------------------------------ */
/* The .IPP driver */

static short ipp;  /* its reference number, 0 before it is opened */

#if defined(__powerpc__)
/* Spare TCP streams (MP mode with __mac_mp_net; "Stalls" above). A task
   that needs a TCP stream (connect, accept, listen) takes a spare, which
   the main thread has made: SPARE of them when it opens the driver, after
   it has made and released PREWARM streams (that grows Open Transport's
   memory, at a time when it can grow), and again at its waits in the
   library (sock_idle, from __mac_mp_blue_poll) once a task has taken one.
   A task makes a stream itself (create_code, at interrupt time) only when
   the spares have run out. A stream that has had a connection is
   released, not kept: under Open Transport a TCPActiveOpen on a stream
   whose connection was aborted fails at once with openFailed (probe reuse,
   11 of 11).

   The main thread makes the spares asynchronously: each slot has its own
   parameter block; sock_idle starts a TCPCreate in every empty slot and, at
   a later wait, takes the ones that have ended. It never waits for one: a
   synchronous TCPCreate could keep the main thread for a minute or more
   while tasks made and released streams without a pause (gxexit: inside
   PBControlSync(TCPCreate) from its first refill to the end of the run, 75
   s; dbg copy, runs G-dbg-1, G-dbg-2). The cause was not the call but the
   main task starved by the driver's completions (mp.c, "owed"): it stopped
   just as well in EventAvail or in a proxy's File Manager call once the
   create was asynchronous (runs K-1, Q-1, R-1), until the tasks backed off
   (net_enter). */
#define SPARE 4              /* spares the main thread keeps ready */
#define PREWARM 16           /* streams made and released at the opening */
#define PREWARM_BUFFER 4096
enum { SP_EMPTY, SP_MAKING, SP_READY };
static struct {
  int state;                 /* SP_: changed under spare_lk */
  StreamPtr s;               /* SP_READY */
  char *buf;                 /* its receive buffer, TCP_BUFFER bytes */
  TCPiopb pb;                /* SP_MAKING: the TCPCreate in progress */
} spare[SPARE];
static volatile long spare_lk;
static volatile long spare_short; /* a task took a spare, or one is being made */
/* For tests: [0] spares taken by tasks, [1] refills at the main thread's
   waits, [2] spares the main thread made, [3] streams tasks made themselves
   (no spare left). */
volatile long __mac_sock_spares[4];
static int engine_used;
void __mac_sock_exit(void);
static void engine_on(void) {
  extern void (*__mac_exit_sockets)(void);
  if (!engine_used) {
    engine_used = 1;
    __mac_exit_sockets = __mac_sock_exit;
  }
}

/* Takes a spare stream, or gives 0. */
static StreamPtr spare_take(char **buf) {
  StreamPtr s = 0;
  int i;
  __mac_ll_lock(&spare_lk);
  for (i = 0; i < SPARE; i++)
    if (spare[i].state == SP_READY) {
      s = spare[i].s;
      *buf = spare[i].buf;
      spare[i].s = 0;
      spare[i].buf = 0;
      spare[i].state = SP_EMPTY;
      break;
    }
  spare_short = 1;
  __mac_ll_unlock(&spare_lk);
  return s;
}

/* The main thread: takes the spares whose TCPCreate has ended, and starts
   one in each empty slot. Gives the number still being made. */
static int spare_fill(void) {
  int i, making = 0;
  for (i = 0; i < SPARE; i++) {
    if (spare[i].state == SP_MAKING && spare[i].pb.ioResult <= 0) {
      __mac_ll_lock(&spare_lk);
      if (spare[i].pb.ioResult == noErr) {
        spare[i].s = spare[i].pb.tcpStream;
        spare[i].state = SP_READY;
        __mac_sock_spares[2]++;
      } else {
        spare[i].state = SP_EMPTY;
      }
      __mac_ll_unlock(&spare_lk);
      if (spare[i].state == SP_EMPTY) {
        free(spare[i].buf);
        spare[i].buf = 0;
        continue;            /* not again at once: at the next wait */
      }
    }
    if (spare[i].state == SP_EMPTY && !__atomic_load_n(&net_exiting, __ATOMIC_SEQ_CST)) {
      char *b = malloc(TCP_BUFFER);
      if (!b)
        break;
      spare[i].buf = b;
      memset(&spare[i].pb, 0, sizeof spare[i].pb);
      spare[i].pb.ioCRefNum = ipp;
      spare[i].pb.csCode = TCPCreate;
      spare[i].pb.ioResult = inProgress;
      spare[i].pb.csParam.create.rcvBuff = b;
      spare[i].pb.csParam.create.rcvBuffLen = TCP_BUFFER;
      spare[i].state = SP_MAKING; /* only the main thread reads a MAKING slot */
      PBControlAsync((ParmBlkPtr)&spare[i].pb);
    }
    if (spare[i].state == SP_MAKING)
      making++;
  }
  return making;
}

/* The opening of the driver in MP mode (main thread): the calls are
   asynchronous (call: the main thread polls, and serves the tasks). */
static OSErr call(void *pb, short code);
static void prewarm(void) {
  StreamPtr s[PREWARM];
  char *b[PREWARM];
  int i, n = 0;
  unsigned long long end;
  for (i = 0; i < PREWARM; i++) {
    TCPiopb pb;
    if (!(b[n] = malloc(PREWARM_BUFFER)))
      break;
    memset(&pb, 0, sizeof pb);
    pb.csParam.create.rcvBuff = b[n];
    pb.csParam.create.rcvBuffLen = PREWARM_BUFFER;
    if (call(&pb, TCPCreate) != noErr) {
      free(b[n]);
      break;
    }
    s[n++] = pb.tcpStream;
  }
  for (i = 0; i < n; i++) {
    TCPiopb pb;
    memset(&pb, 0, sizeof pb);
    pb.tcpStream = s[i];
    call(&pb, TCPRelease);
    free(b[i]);
  }
  engine_on(); /* exit releases the spares */
  /* The first spares, waited for (up to 2 s), so that the first sockets
     find them. */
  end = __mac_microseconds() + 2000000ULL;
  while (spare_fill() && __mac_microseconds() < end)
    __mac_wait();
}

/* The main thread at its waits in the library (__mac_mp_blue_poll). */
static void sock_idle(void) {
  static int in;
  if (!__atomic_load_n(&spare_short, __ATOMIC_ACQUIRE) || in || !ipp ||
      __atomic_load_n(&net_exiting, __ATOMIC_SEQ_CST))
    return;
  in = 1;
  __atomic_store_n(&spare_short, 0, __ATOMIC_RELEASE);
  __mac_sock_spares[1]++;
  /* Open Transport makes the stream inside the call, and may read the disk
     for it: ahead of the tasks' file calls, as the opening below (mp.c,
     __mac_mp_blue_hold). */
  __mac_mp_blue_hold(1);
  if (spare_fill())
    __atomic_store_n(&spare_short, 1, __ATOMIC_RELEASE); /* look again at the next wait */
  __mac_mp_blue_hold(0);
  in = 0;
}
#endif

static void open_driver(void *p) {
  OSErr err;
  if (ipp) {
    *(OSErr *)p = noErr;
    return;
  }
  /* Loading TCP/IP reads the disk: ahead of the tasks' file calls
     (mp.c, __mac_mp_blue_hold; 0.3 to 0.8 s instead of 25 ms behind them,
     stress_window runs of the integration). */
  __mac_mp_blue_hold(1);
  err = OpenDriver((ConstStringPtr) "\p.IPP", &ipp);
  if (err != noErr)
    ipp = 0;
#if defined(__powerpc__)
  else if (__mac_mp_net) {
    extern void (*__mac_sock_idle)(void);
    prewarm();
    __mac_sock_idle = sock_idle;
  }
#endif
  __mac_mp_blue_hold(0);
  *(OSErr *)p = err;
}

/* Opens the .IPP driver the first time (on the main thread: OpenDriver is
   no call for a task). Gives 0, or -1 with errno. */
static int driver(void) {
  OSErr err;
  if (ipp)
    return 0;
#if defined(__powerpc__)
  if (__mac_mp_on_task())
    __mac_blue_call(open_driver, &err);
  else
#endif
    open_driver(&err);
  if (err != noErr) {
    errno = ENETDOWN;
    return -1;
  }
  return 0;
}

/* errno for a MacTCP result. */
static int tcp_errno(OSErr err) {
  switch (err) {
  case openFailed: return ECONNREFUSED;
  case connectionTerminated: return ECONNRESET;
  case connectionDoesntExist: return ENOTCONN;
  case connectionClosing: return EPIPE;
  case connectionExists:
  case duplicateSocket: return EADDRINUSE;
  case commandTimeout: return ETIMEDOUT;
  case insufficientResources:
  case outOfMemory: return ENOBUFS;
  case invalidLength: return EINVAL;
  case ipBadAddr: return EADDRNOTAVAIL;
  case ipBadLapErr:
  case ipBadCnfgErr:
  case ipNoCnfgErr:
  case ipLoadErr: return ENETDOWN;
  default: return EIO;
  }
}

/* ------------------------------------------------------------------ */
/* Calls, and waits */

/* A trace of the engine's steps, for tests (built with MAC_SOCK_TRACE):
   triples (code << 24 | low bits of the socket's address, value, ms). */
#if defined(__powerpc__)
volatile unsigned long __mac_sock_trace[768];
volatile unsigned long __mac_sock_trace_at;
extern unsigned long long __mac_microseconds(void);
#ifdef MAC_SOCK_TRACE
static void tr(int code, const void *k, unsigned long v) {
  unsigned long i = __atomic_fetch_add(&__mac_sock_trace_at, 1, __ATOMIC_RELAXED) % 256 * 3;
  __mac_sock_trace[i] = (unsigned long)code << 24 | ((unsigned long)k & 0xFFFFFF);
  __mac_sock_trace[i + 1] = v;
  __mac_sock_trace[i + 2] = (unsigned long)(__mac_microseconds() / 1000);
}
#define TR(c, k, v) tr(c, k, (unsigned long)(v))
#else /* the trace is kept only when the library is built with MAC_SOCK_TRACE */
#define TR(c, k, v) ((void)0)
#endif
#else
#define TR(c, k, v) ((void)0)
#endif

#if defined(__powerpc__)
/* 1 when calls that wait for the network end with a completion routine
   that wakes the waiting tasks (MP mode, __mac_mp_net). */
#define ENGINE() (__mac_mp_net)

/* Wakes the tasks that wait on k. Interrupt-safe: reads words, signals. */
static void wake(struct sock *k) {
  int i;
  if (!k)
    return;
  for (i = 0; i < NWATCH; i++) {
    unsigned long s = __atomic_load_n(&k->watch[i], __ATOMIC_ACQUIRE);
    if (s) {
      OSStatus r = MPSignalSemaphore((MPSemaphoreID)s);
      TR(9, k, (unsigned long)r << 16 | i);
      (void)r;
    }
  }
}

/* The completion routine of every asynchronous call (A0: the parameter
   block, which is the start of its struct apb). The last thing it does is
   to clear busy: after that the block's memory may be reused or freed. */
/* Counters, for tests: [0] deferred tasks installed, [1] run, [2] completions,
   [3] the last deferred task's parameter, [4] the last apb a task started,
   [5] the last completion's block, [6] DTInstall failures, [7] the last
   PBControlAsync result from a deferred task. */
volatile long __mac_sock_stats[8];

static void io_done(TCPiopb *pb) {
  struct apb *a = (struct apb *)pb;
  __mac_sock_stats[2]++;
  __mac_sock_stats[5] = (long)pb;
  struct sock *k = a->k;
  TR(8, k, (unsigned long)pb << 8 | (pb->csCode & 0xFF));
  /* busy is cleared before the waiters are woken: signalling a semaphore
     here can switch at once to the waiting MP task, which must then see the
     call finished (else it waits again and nothing wakes it). After busy is
     clear the block may be reused, so only k is touched; cb keeps k from
     being freed until this routine is done with it (sock_free). */
  if (k)
    k->cb++;
  __atomic_store_n(&a->busy, 0, __ATOMIC_RELEASE);
  if (k) {
    wake(k);
    k->cb--;
  }
}
/* uppIOCompletionProcInfo: register based, the parameter block in A0. */
static RoutineDescriptor done_rd = {0xAAFE, 7, 0, 0, 0, 0, 0, {{0x00009802, 0, 1, 4, (ProcPtr)io_done, 0, 0}}};

/* A deferred task that starts a task's call (A1: its struct apb). */
static void dt_start(long param) {
  struct apb *a = (struct apb *)param;
  __mac_sock_stats[1]++;
  __mac_sock_stats[3] = param;
  __mac_sock_stats[7] = PBControlAsync((ParmBlkPtr)&a->pb);
}
/* uppDeferredTaskProcInfo: register based, dtParam in A1. */
static RoutineDescriptor dt_rd = {0xAAFE, 7, 0, 0, 0, 0, 0, {{0x0000B802, 0, 1, 4, (ProcPtr)dt_start, 0, 0}}};
#define DT_QTYPE 7          /* dtQType */

static int watch_add(struct sock *k, unsigned long sem) {
  int i;
  for (i = 0; i < NWATCH; i++) {
    unsigned long z = 0;
    if (__atomic_compare_exchange_n(&k->watch[i], &z, sem, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return 1;
  }
  return 0;
}

static void watch_del(struct sock *k, unsigned long sem) {
  int i;
  for (i = 0; i < NWATCH; i++) {
    unsigned long v = sem;
    if (__atomic_compare_exchange_n(&k->watch[i], &v, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return;
  }
}
#else
#define ENGINE() 0
static void wake(struct sock *k) { (void)k; }
#endif

/* Starts a control call of the driver. */
static void start(struct apb *a, short code) {
  TCPiopb *p = &a->pb.t;
  p->ioCRefNum = ipp;
  p->csCode = code;
  p->ioResult = inProgress;
#if defined(__powerpc__)
  if (ENGINE()) {
    /* a read (TCPRcv, udpRead) makes, opens or closes no stream: mp.c paces it lighter */
    if (!net_enter_k(code == TCPRcv || code == udpRead)) {
      /* the program is ending: no new call (the caller sees it ended) */
      p->ioResult = connectionTerminated;
      __atomic_store_n(&a->busy, 0, __ATOMIC_RELEASE);
      return;
    }
    p->ioCompletion = (ProcPtr)&done_rd;
    engine_on();
    __atomic_store_n(&a->busy, 1, __ATOMIC_RELEASE);
    if (__mac_mp_on_task()) {
      memset(&a->dt, 0, sizeof a->dt);
      a->dt.qType = DT_QTYPE;
      a->dt.dtAddr = (DeferredTaskUPP)&dt_rd;
      a->dt.dtParam = (long)a;
      __mac_sock_stats[0]++;
      __mac_sock_stats[4] = (long)a;
      if (DTInstall(&a->dt) != noErr) {
        __mac_sock_stats[6]++;
        p->ioResult = insufficientResources;
        __atomic_store_n(&a->busy, 0, __ATOMIC_RELEASE);
      }
      net_leave();
      return;
    }
    PBControlAsync((ParmBlkPtr)p);
    net_leave();
    return;
  }
#endif
  p->ioCompletion = 0;
  PBControlAsync((ParmBlkPtr)p);
}

/* Tells if the call of pb has ended. */
static int done(const void *pb) { return ((const TCPiopb *)pb)->ioResult <= 0; }

/* Tells if the call of a has ended and nothing of the system touches a any
   more (its completion routine has run). */
static int finished(struct apb *a) {
  if (ENGINE())
    return !__atomic_load_n(&a->busy, __ATOMIC_ACQUIRE);
  return done(&a->pb);
}

/* Makes a control call and waits for its end. Gives its result. A task
   makes it synchronously: the system runs it without the main thread. */
static OSErr call(void *pb, short code) {
  TCPiopb *p = pb;
#if defined(__powerpc__)
  if (ENGINE() && __mac_mp_on_task()) {
    p->ioCompletion = 0;
    p->ioCRefNum = ipp;
    p->csCode = code;
    return PBControlSync((ParmBlkPtr)p);
  }
#endif
  p->ioCompletion = 0;
  p->ioCRefNum = ipp;
  p->csCode = code;
  p->ioResult = inProgress;
  PBControlAsync((ParmBlkPtr)p);
  NEW_WAIT();
  while (!done(pb))
    __mac_wait();
  return p->ioResult;
}

/* A thread's wait for a socket: a task sleeps on its semaphore, which k's
   completions and closers signal; the main thread (and a proxy) polls. */
struct waiter {
  struct sock *k;
  unsigned long sem;
  int listed;
};

static void wait_begin(struct waiter *w, struct sock *k) {
  w->k = k;
  w->sem = 0;
  w->listed = 0;
  NEW_WAIT();
#if defined(__powerpc__)
  if (ENGINE() && (w->sem = __mac_mp_self_sem()) != 0)
    w->listed = watch_add(k, w->sem);
  __atomic_thread_fence(__ATOMIC_SEQ_CST); /* listed before the caller looks */
#endif
}

/* One wait, until something may have changed or the deadline (now_us; 0:
   none). Callers look again. */
static void wait_step(struct waiter *w, unsigned long long deadline) {
#if defined(__powerpc__)
  TR(6, w->k, w->sem << 4 | w->listed);
  if (w->sem) {
    if (!w->listed) {
      /* no room among the socket's waiters: look again every 10 ms */
      unsigned long long p = now_us() + 10000;
      if (!deadline || p < deadline)
        deadline = p;
    }
    __mac_mp_block(deadline);
    TR(7, w->k, 0);
    return;
  }
#endif
  (void)w;
  (void)deadline;
  __mac_wait();
}

/* Looks after the closed sockets, 20 times a second at most (linger_reap): a
   program that waits for the other end of one, in itself maybe, closes and
   makes no socket meanwhile. */
#if defined(__powerpc__)
static void linger_look(void);
#else
#define linger_look() ((void)0)
#endif

/* A step of a wait that a signal for this thread ends (pthread_kill): gives 1
   with EINTR then. Nothing wakes the task for one, so it looks 10 times a
   second. */
static int wait_or_signal(struct waiter *w, unsigned long long deadline) {
  unsigned long long look = now_us() + 100000;
  wait_step(w, deadline && deadline < look ? deadline : look);
  linger_look();
  return __mac_thread_signal();
}

static void wait_end(struct waiter *w) {
#if defined(__powerpc__)
  if (w->listed)
    watch_del(w->k, w->sem);
#endif
  w->listed = 0;
}

/* Waits up to ms for the call of a to finish. Gives 1 when it did. */
static int settle(struct apb *a, unsigned long ms) {
  unsigned long long end = now_us() + (unsigned long long)ms * 1000;
  NEW_WAIT();
  while (!finished(a)) {
    if (now_us() >= end || EXITING())
      return 0;
#if defined(__powerpc__)
    if (__mac_mp_on_task()) {
      __mac_mp_block(now_us() + 2000);
      continue;
    }
#endif
    __mac_wait();
  }
  return 1;
}

/* Gives our IP address, or 0. */
in_addr_t __mac_ip_address(void) {
  in_addr_t mask;
  return __mac_ip_config(&mask);
}

in_addr_t __mac_ip_config(in_addr_t *mask) {
  GetAddrParamBlock pb;
  if (driver() < 0)
    return 0;
  memset(&pb, 0, sizeof pb);
  if (call(&pb, ipctlGetAddr) != noErr)
    return 0;
  *mask = pb.ourNetMask;
  return pb.ourAddress;
}

/* ------------------------------------------------------------------ */
/* TCP streams */

#if defined(__powerpc__)
static void create_on_main(void *pb) {
  TCPiopb *p = pb;
  p->ioResult = call(p, p->csCode);
}
#endif

/* TCPCreate or udpCreate. From an MP task it runs at interrupt time and
   fails with insufficientResources when Open Transport has no memory left
   that it can use there ("Stalls"); the memory may come back when a stream
   is released. So a task tries again for about 200 ms, then has the main
   thread make the call. A task's TCP streams normally come from the spares
   (new_stream), so this is the case only when they have run out. */
static OSErr create_code(void *pb, short code) {
  OSErr err = call(pb, code);
#if defined(__powerpc__)
  int i;
  if (err != insufficientResources || !__mac_mp_on_task() || EXITING())
    return err;
  for (i = 0; i < 20 && err == insufficientResources; i++) {
    AbsoluteTime when = AddDurationToAbsolute(10, UpTime());
    __mac_sock_streams[1]++;
    MPDelayUntil(&when);
    err = call(pb, code);
  }
  if (err == insufficientResources) {
    ((TCPiopb *)pb)->csCode = code;
    __mac_blue_call(create_on_main, pb);
    err = ((TCPiopb *)pb)->ioResult;
  }
#endif
  return err;
}
#define create(pb) create_code(pb, TCPCreate)

/* Makes a TCP stream for socket k. Gives 0, or -1 with errno. With wait 0
   a task that finds no spare tries once: it neither waits for memory nor for
   the main thread. */
static int new_stream(struct stream *t, struct sock *k, int wait) {
  OSErr err;
  TCPiopb pb;
  (void)wait;                   /* 68k has no tasks */
  memset(t, 0, sizeof *t);
  t->a.k = k;
  if (__mac_sock_streams[4] > 0) {
    __mac_sock_streams[4]--;
    errno = ENOBUFS;
    return -1;
  }
  if (!net_enter()) {
    errno = ENETDOWN;
    return -1;
  }
#if defined(__powerpc__)
  if (ENGINE() && __mac_mp_on_task()) {
    t->s = spare_take(&t->buf);
    __mac_mp_wake_main();       /* it makes the next one, and may be asleep */
    if (t->s != 0) {
      __mac_sock_spares[0]++;
      __mac_sock_streams[0]++;
      net_leave();
      return 0;
    }
    __mac_sock_spares[3]++;
  }
#endif
  t->buf = malloc(TCP_BUFFER);
  if (!t->buf) {
    net_leave();
    errno = ENOBUFS;
    return -1;
  }
  memset(&pb, 0, sizeof pb);
  pb.csParam.create.rcvBuff = t->buf;
  pb.csParam.create.rcvBuffLen = TCP_BUFFER;
  pb.csParam.create.notifyProc = 0;
#if defined(__powerpc__)
  if (ENGINE() && __mac_mp_on_task()) {
    /* No spare: the task makes the stream itself, at interrupt time, where
       Open Transport cannot grow its memory. When it has none
       (insufficientResources), the task looks for a spare that the main
       thread has made meanwhile and tries again, 5 times 10 ms apart; then
       it has the main thread make the stream (a request: WakeUpProcess
       wakes a main thread asleep in WaitNextEvent). A main thread in an
       event loop makes it within its next pass; one that computes makes it
       at its next wait in the library, so the wait has no other bound
       (sockstorm 16c: 15 s, the length of the compute, on the library before
       this change too). */
    int i;
    err = call(&pb, TCPCreate);
    for (i = 0; wait && i < 5 && err == insufficientResources && !EXITING(); i++) {
      AbsoluteTime when = AddDurationToAbsolute(10, UpTime());
      char *b;
      StreamPtr sp;
      __mac_sock_streams[1]++;
      MPDelayUntil(&when);
      if ((sp = spare_take(&b)) != 0) {
        free(t->buf);
        t->buf = b;
        t->s = sp;
        __mac_sock_spares[0]++;
        __mac_sock_streams[0]++;
        net_leave();
        return 0;
      }
      err = call(&pb, TCPCreate);
    }
    if (wait && err == insufficientResources && !EXITING()) {
      pb.csCode = TCPCreate;
      __mac_blue_call(create_on_main, &pb);
      err = pb.ioResult;
    }
  } else
#endif
    err = create(&pb);
  if (err != noErr) {
    __mac_sock_streams[2] = err;
    free(t->buf);
    t->buf = 0;
    net_leave();
    errno = tcp_errno(err);
    return -1;
  }
  t->s = pb.tcpStream;
  __mac_sock_streams[0]++;
  net_leave();
  return 0;
}

static void tcp_abort(StreamPtr s) {
  TCPiopb pb;
  memset(&pb, 0, sizeof pb);
  pb.tcpStream = s;
  call(&pb, TCPAbort);
}

/* Ends a TCP stream and its connection at once, after the calls of the
   blocks given (its own and others on it) have ended. Gives 0 when a call
   did not end: the stream and its memory are then left as they are. */
static int release_with(struct stream *t, struct apb **more, int nmore) {
  TCPiopb pb;
  int i, busy = !finished(&t->a);
  OSErr err;
  if (!t->s)
    return 1;
  /* once exit has begun, exit releases the stream (a section: exit waits
     for one that has begun, so a stream is never released twice) */
  if (!net_enter())
    return 0;
  for (i = 0; i < nmore; i++)
    busy |= !finished(more[i]);
  if (busy) {
    /* An abort just after a call has started can come before Open Transport
       has begun the call, and then does nothing (a passive open would wait
       for ever, and keep its port): so again until they have ended. */
    unsigned long long end = now_us() + 5000000ULL;
    do {
      tcp_abort(t->s);
      busy = !settle(&t->a, 5);
      for (i = 0; i < nmore && !busy; i++)
        busy = !settle(more[i], 5);
    } while (busy && now_us() < end && !EXITING());
    if (busy) {
      __mac_sock_streams[3]++;
      net_leave();
      return 0;
    }
  }
  memset(&pb, 0, sizeof pb);
  pb.tcpStream = t->s;
  err = call(&pb, TCPRelease);
  if (err == noErr)
    __mac_sock_streams[0]--;
  if (err == noErr || err == invalidStreamPtr)
    free(t->buf);               /* else the driver may use it still */
  else
    __mac_sock_streams[3]++;
  t->s = 0;
  t->buf = 0;
  net_leave();
  return 1;
}

static int release(struct stream *t) { return release_with(t, NULL, 0); }

/* Starts a passive open on a stream: it waits for a connection to
   host and port. */
static void passive(struct stream *t, ip_addr host, unsigned short port) {
  memset(&t->a.pb.t.csParam, 0, sizeof t->a.pb.t.csParam);
  t->a.pb.t.tcpStream = t->s;
  t->a.pb.t.csParam.open.localHost = host;
  t->a.pb.t.csParam.open.localPort = port;
  start(&t->a, TCPPassiveOpen);
}

/* Gets the status of a stream's connection. Gives the MacTCP result. */
static OSErr status(StreamPtr s, TCPStatusPB *st) {
  TCPiopb pb;
  OSErr err;
  memset(&pb, 0, sizeof pb);
  pb.tcpStream = s;
  err = call(&pb, TCPStatus);
  *st = pb.csParam.status;
  return err;
}

/* ------------------------------------------------------------------ */
/* AF_INET */

static struct inet *live;           /* every AF_INET socket's part */

static int in_addr_of(const struct sockaddr *a, socklen_t len, ip_addr *host, unsigned short *port) {
  const struct sockaddr_in *in = (const struct sockaddr_in *)a;
  if (len < sizeof *in || a->sa_family != AF_INET) {
    errno = a && a->sa_family == AF_INET6 ? EAFNOSUPPORT : EINVAL;
    return -1;
  }
  *host = in->sin_addr.s_addr;
  *port = in->sin_port;
  return 0;
}

static int udp_open(struct sock *k);

/* The TCP sockets of this program that have a port: MacTCP finds a port
   in use only when it opens a stream, so bind looks here first. */
#define MAX_BOUND 32
static struct sock *bound[MAX_BOUND];

/* Tells if another TCP socket of this program has the port of k on an
   address that overlaps, and neither socket permits reuse (GLOCK held). */
static int port_in_use(struct sock *k) {
  int i;
  for (i = 0; i < MAX_BOUND; i++) {
    struct sock *o = bound[i];
    if (!o || o == k || o->port != k->port)
      continue;
    if (o->host != k->host && o->host != INADDR_ANY && k->host != INADDR_ANY)
      continue;
    if (!(o->reuse && k->reuse) || o->listening)
      return 1;
  }
  return 0;
}

/* Adds k to the TCP sockets that have a port, or removes it (GLOCK
   held). */
static void set_bound(struct sock *k, int on) {
  int i, free_slot = -1;
  for (i = 0; i < MAX_BOUND; i++) {
    if (bound[i] == k) {
      if (!on)
        bound[i] = NULL;
      return;
    }
    if (!bound[i] && free_slot < 0)
      free_slot = i;
  }
  if (on && free_slot >= 0)
    bound[free_slot] = k;
}

/* Keeps the address for the socket. MacTCP takes a TCP stream's port
   when it opens a connection; a UDP socket gets its stream (and port)
   now. A TCP port that another socket of this program has fails with
   EADDRINUSE, and port 0 gets a free port from 49152 to 65535 now. */
static int inet_bind(struct sock *k, const struct sockaddr *a, socklen_t len) {
  ip_addr host;
  unsigned short port;
  int r = 0;
  if (in_addr_of(a, len, &host, &port) < 0)
    return -1;
  k->host = host;
  k->port = port;
  if (k->type == SOCK_DGRAM)
    return udp_open(k);
  GLOCK();
  if (!port) {
    /* Choose the port now, so that getsockname gives it before listen. */
    static unsigned short next;
    int tries;
    if (!next)
      next = (unsigned short)(49152 + (now_us() / 16667) % 8192);
    for (tries = 0; tries < 16384; tries++) {
      k->port = htons(next);
      next = next >= 65535 ? 49152 : next + 1;
      if (!port_in_use(k))
        break;
    }
  } else if (port_in_use(k)) {
    k->port = 0;
    r = -1;
  }
  if (r == 0)
    set_bound(k, 1);
  GUNLOCK();
  if (r < 0)
    errno = EADDRINUSE;
  return r;
}

/* Makes a UDP socket's stream the first time. */
static int udp_open(struct sock *k) {
  struct inet *n = k->impl;
  UDPiopb pb;
  OSErr err;
  char *buf;
  if (n->us)
    return 0;
  if (!net_enter()) {
    errno = ENETDOWN;
    return -1;
  }
  buf = malloc(UDP_BUFFER);
  if (!buf) {
    net_leave();
    errno = ENOBUFS;
    return -1;
  }
  memset(&pb, 0, sizeof pb);
  pb.csParam.create.rcvBuff = buf;
  pb.csParam.create.rcvBuffLen = UDP_BUFFER;
  pb.csParam.create.localPort = k->port;
  err = create_code(&pb, udpCreate);
  if (err != noErr) {
    free(buf);
    net_leave();
    errno = tcp_errno(err);
    return -1;
  }
  LOCK(n);
  if (n->us) {
    /* another thread made one meanwhile */
    UNLOCK(n);
    memset(&pb.csParam, 0, sizeof pb.csParam);
    call(&pb, udpRelease);
    free(buf);
    net_leave();
    return 0;
  }
  n->ubuf = buf;
  n->us = pb.udpStream;
  k->port = pb.csParam.create.localPort;
  UNLOCK(n);
  net_leave();
  return 0;
}

/* Starts a UDP read, unless one is in progress or has data (lk held). */
static void udp_read(struct inet *n) {
  if (n->reading)
    return;
  memset(&n->ur.pb.u, 0, sizeof n->ur.pb.u);
  n->ur.pb.u.udpStream = n->us;
  n->ur.pb.u.csParam.receive.timeOut = 0;  /* no time-out */
  start(&n->ur, udpRead);
  n->reading = 1;
}

/* Starts to wait for connections: opens up to "backlog" passive TCP streams
   on the bound port. */
static int inet_listen(struct sock *k, int backlog) {
  struct inet *n = k->impl;
  int i, want;
  if (k->type != SOCK_STREAM) {
    errno = EOPNOTSUPP;
    return -1;
  }
  if (n->npend)
    return 0;
  want = backlog < 1 ? 1 : backlog > MAX_PENDING ? MAX_PENDING : backlog;
  for (i = 0; i < want; i++) {
    struct stream t;
    if (new_stream(&t, k, 1) < 0)
      break;
    LOCK(n);
    n->pend[n->npend] = t;
    passive(&n->pend[n->npend], k->host, k->port);
    n->npend++;
    UNLOCK(n);
    if (k->port == 0) {
      /* MacTCP chose the port: the next streams wait on it too. */
      TCPStatusPB st;
      if (status(t.s, &st) == noErr)
        k->port = st.localPort;
    }
  }
  if (!n->npend)
    return -1;
  /* The passive opens begin at interrupt time: until they have, a
     connection to the port is reset. */
  {
    unsigned long long end = now_us() + 1000000ULL;
    for (i = 0; i < n->npend; i++) {
      TCPStatusPB st;
      while (!finished(&n->pend[i].a) && status(n->pend[i].s, &st) == noErr && st.connectionState != TCPSListen &&
             now_us() < end && !EXITING())
        settle(&n->pend[i].a, 1);
    }
  }
  if (k->port) {
    GLOCK();
    set_bound(k, 1);
    GUNLOCK();
  }
  return 0;
}

/* Gives a waiting stream whose passive open has ended, or -1 (lk
   held). */
static int accepted(struct inet *n) {
  int i;
  for (i = 0; i < n->npend; i++)
    if (n->pend[i].s && !n->taken[i] && finished(&n->pend[i].a))
      return i;
  return -1;
}

/* Opens a passive stream in each place of a listener that has none, because
   there was no memory for one when its last was accepted. wait is
   new_stream's. */
static void refill(struct sock *k, int wait) {
  struct inet *n = k->impl;
  struct stream fresh;
  int i, empty;
  for (i = 0; i < n->npend; i++) {
    LOCK(n);
    empty = !n->pend[i].s && !n->taken[i] && !k->aborted && !k->lclosed;
    if (empty)
      n->taken[i] = 1;
    UNLOCK(n);
    if (!empty)
      continue;
    empty = !net_enter();
    if (!empty && new_stream(&fresh, k, wait) < 0) {
      net_leave();
      empty = 1;
    }
    LOCK(n);
    if (!empty) {
      n->pend[i] = fresh;
      passive(&n->pend[i], k->host, k->port);
    }
    n->taken[i] = 0;
    UNLOCK(n);
    if (empty)
      return;                   /* still none; relisten or the next accept tries again */
    net_leave();
  }
}

/* A listener with no waiting stream left gets no connection, so nothing
   would wake a thread that waits for one: whoever waits (poll, accept) calls
   this at each look, and it tries to make a stream every REFILL_US. Gives
   the time to look again, or 0 when the listener has a stream. */
static unsigned long long relisten(struct sock *k) {
  struct inet *n = k->impl;
  unsigned long long now, when = 0;
  int i, due = 0;
  if (k->aborted || k->lclosed)
    return 0;
  LOCK(n);
  for (i = 0; i < n->npend && !n->pend[i].s; i++)
    ;
  if (i == n->npend) {
    now = refill_clock();
    due = now >= n->again || n->again - now > REFILL_US; /* or the clock changed: MP mode began */
    if (due)
      n->again = now + REFILL_US;
    when = n->again;
  }
  UNLOCK(n);
  if (due)
    refill(k, 0);
  return when;
}

/* Gives the first stream that has a connection to the new socket "c", and
   opens a new passive stream in its place. */
static int inet_accept(struct sock *k, struct sock *c, int nonblock) {
  struct inet *n = k->impl, *cn = c->impl;
  struct stream *t, fresh;
  struct waiter w;
  int i, r = 0;
  OSErr err;
  refill(k, 1);
  wait_begin(&w, k);
  for (;;) {
    if (k->aborted) {
      errno = EBADF;
      r = -1;
      break;
    }
    if (k->lclosed) {
      errno = EINVAL;
      r = -1;
      break;
    }
    LOCK(n);
    i = accepted(n);
    if (i >= 0) {
      t = &n->pend[i];
      err = t->a.pb.t.ioResult;
      if (err == noErr) {
        n->taken[i] = 1;
        UNLOCK(n);
        break;
      }
      /* The open failed (a time-out or an abort): wait again, unless the
         listener is being shut down or closed. */
      if (!k->aborted && !k->lclosed)
        passive(t, k->host, k->port);
      UNLOCK(n);
      continue;
    }
    UNLOCK(n);
    if (nonblock) {
      errno = EAGAIN;
      r = -1;
      break;
    }
    if (wait_or_signal(&w, relisten(k))) {
      r = -1;
      break;
    }
  }
  wait_end(&w);
  if (r < 0)
    return r;
  if (!net_enter()) {
    /* the program is ending: the stream stays the listener's (exit ends it) */
    errno = ECONNABORTED;
    return -1;
  }
  t = &n->pend[i];
  cn->conn.s = t->s;
  cn->conn.buf = t->buf;
  cn->conn.a.pb.t = t->a.pb.t;
  cn->conn.a.k = c;
  c->peer_host = t->a.pb.t.csParam.open.remoteHost;
  c->peer_port = t->a.pb.t.csParam.open.remotePort;
  c->host = t->a.pb.t.csParam.open.localHost;
  c->port = t->a.pb.t.csParam.open.localPort;
  c->connected = 1;
  if (k->aborted || k->lclosed || new_stream(&fresh, k, 1) < 0) {
    LOCK(n);
    t->s = 0;
    t->buf = 0;
    n->taken[i] = 0;
    UNLOCK(n);
    wake(k);                    /* the others that wait: it may be the last (relisten) */
    net_leave();
    return 0;
  }
  LOCK(n);
  *t = fresh;
  passive(t, k->host, k->port);
  n->taken[i] = 0;
  UNLOCK(n);
  net_leave();
  return 0;
}

/* Opens a TCP connection (active open) to the address, or sets the peer
   address of a UDP socket. */
static int inet_connect(struct sock *k, const struct sockaddr *a, socklen_t len, int nonblock) {
  struct inet *n = k->impl;
  ip_addr host;
  unsigned short port;
  struct waiter w;
  struct stream t;
  if (in_addr_of(a, len, &host, &port) < 0)
    return -1;
  if (k->type == SOCK_DGRAM) {
    k->peer_host = host;
    k->peer_port = port;
    k->connected = 1;
    return udp_open(k);
  }
  if (k->connected) {
    errno = EISCONN;
    return -1;
  }
  if (k->connecting) {
    errno = EALREADY;
    return -1;
  }
  if (!net_enter()) {
    errno = ENETDOWN;
    return -1;
  }
  if (new_stream(&t, k, 1) < 0) {
    net_leave();
    return -1;
  }
  LOCK(n);
  n->conn = t;
  memset(&n->conn.a.pb.t.csParam, 0, sizeof n->conn.a.pb.t.csParam);
  n->conn.a.pb.t.tcpStream = n->conn.s;
  n->conn.a.pb.t.csParam.open.remoteHost = host;
  n->conn.a.pb.t.csParam.open.remotePort = port;
  n->conn.a.pb.t.csParam.open.localPort = k->port;
  n->conn.a.pb.t.csParam.open.ulpTimeoutValue = 30;
  n->conn.a.pb.t.csParam.open.ulpTimeoutAction = 1;   /* abort */
  n->conn.a.pb.t.csParam.open.validityFlags = timeoutValue | timeoutAction;
  k->peer_host = host;
  k->peer_port = port;
  k->connecting = 1;
  TR(1, k, &n->conn.a);
  n->opening = now_us();
  start(&n->conn.a, TCPActiveOpen);
  UNLOCK(n);
  net_leave();
  if (nonblock) {
    errno = EINPROGRESS;
    return -1;
  }
  wait_begin(&w, k);
  while (!finished(&n->conn.a) && !k->aborted)
    if (wait_or_signal(&w, 0)) {
      wait_end(&w);
      return -1;                /* EINTR: the connect goes on, as one that does not wait */
    }
  wait_end(&w);
  TR(2, k, n->conn.a.pb.t.ioResult);
  if (k->aborted && !finished(&n->conn.a)) {
    errno = EBADF;
    return -1;
  }
  return __mac_sock_connected(k);
}

/* Ends a connect in progress whose call has ended: gives 0, or -1 with
   errno and the socket's error set. Only one thread does it. */
int __mac_sock_connected(struct sock *k) {
  struct inet *n = k->impl;
  OSErr err;
  int mine;
  LOCK(n);
  mine = k->connecting && finished(&n->conn.a);
  if (mine)
    k->connecting = 0;
  UNLOCK(n);
  if (!mine) {
    if (k->connected)
      return 0;
    errno = k->error ? k->error : EALREADY;
    return -1;
  }
  err = n->conn.a.pb.t.ioResult;
  if (err != noErr) {
    release(&n->conn);
    k->error = tcp_errno(err);
    /* MacTCP says "terminated" both when the other end refuses and when it
       does not answer for the 30 seconds of ulpTimeoutValue */
    if (err == connectionTerminated && !k->aborted)
      k->error = now_us() - n->opening > 28000000ULL ? ETIMEDOUT : ECONNREFUSED;
    errno = k->error;
    return -1;
  }
  k->host = n->conn.a.pb.t.csParam.open.localHost;
  k->port = n->conn.a.pb.t.csParam.open.localPort;
  k->connected = 1;
  return 0;
}

/* Takes the result of a connect in progress (O_NONBLOCK) before another call
   on the socket: after at most us microseconds (0: no wait). */
static void connect_look(struct sock *k, unsigned long long us) {
  struct inet *n = k->impl;
  unsigned long long end;
  struct waiter w;
  if (!k->connecting)
    return;
  if (us && !finished(&n->conn.a)) {
    end = now_us() + us;
    wait_begin(&w, k);
    while (k->connecting && !k->aborted && !finished(&n->conn.a) && now_us() < end)
      wait_step(&w, end);
    wait_end(&w);
  }
  if (finished(&n->conn.a)) {
    int e = errno;
    __mac_sock_connected(k);
    errno = e;
  }
}
#define CONNECT_US 75000000ULL  /* a call that waits: as long as a connect */

#if defined(__powerpc__)
/* With completions: a send that must not wait. TCPSend ends only when the
   other end has taken the bytes, so they are copied, and the TCPSends run
   behind the program's back, up to NSEND at a time with OUTBUF bytes; then a
   further send gives EAGAIN and poll no POLLOUT. */

/* Takes the results of the TCPSends that have ended (lk held). */
static void snd_harvest(struct inet *n) {
  struct sendq *q = n->out;
  while (q && q->count && finished(&q->a[q->first])) {
    if (q->a[q->first].pb.t.ioResult != noErr && n->snd_err == noErr)
      n->snd_err = q->a[q->first].pb.t.ioResult;
    q->used -= q->len[q->first];
    q->first = (q->first + 1) % NSEND;
    q->count--;
  }
}

/* Room for a send that is worth a POLLOUT (lk held). */
static int snd_room(struct inet *n) {
  return !n->out || (n->out->count < NSEND && n->out->used <= OUTBUF / 2);
}

/* The error of a send that failed after its call had returned, once; 0 if
   none. */
static int snd_failed(struct sock *k) {
  struct inet *n = k->impl;
  if (n->snd_err == noErr)
    return 0;
  errno = k->aborted ? EBADF : tcp_errno(n->snd_err);
  if (errno == ENOTCONN || errno == ECONNRESET)
    errno = EPIPE;
  return 1;
}

static long send_behind(struct sock *k, const void *buf, size_t len) {
  struct inet *n = k->impl;
  struct sendq *q;
  size_t part;
  int i;
  if (len == 0)
    return 0;
  LOCK(n);
  snd_harvest(n);
  if (snd_failed(k)) {
    UNLOCK(n);
    return -1;
  }
  if (!n->out && (n->out = calloc(1, sizeof *n->out)))
    for (i = 0; i < NSEND; i++)
      n->out->a[i].k = k;
  q = n->out;
  if (!q || q->count == NSEND || q->used == OUTBUF) {
    errno = q ? EAGAIN : ENOBUFS;
    UNLOCK(n);
    return -1;
  }
  if (len > OUTBUF - q->used)
    len = OUTBUF - q->used;
  part = len > OUTBUF - q->at ? OUTBUF - q->at : len;
  memcpy(q->buf + q->at, buf, part);
  memcpy(q->buf, (const char *)buf + part, len - part);
  i = (q->first + q->count) % NSEND;
  q->wds[i][0].length = (uint16_t)part;
  q->wds[i][0].ptr = (Ptr)q->buf + q->at;
  q->wds[i][1].length = (uint16_t)(len - part); /* 0: the end of the list */
  q->wds[i][1].ptr = (Ptr)q->buf;
  q->wds[i][2].length = 0;
  q->len[i] = len;
  q->at = (q->at + len) % OUTBUF;
  q->used += len;
  q->count++;
  memset(&q->a[i].pb.t.csParam, 0, sizeof q->a[i].pb.t.csParam);
  q->a[i].pb.t.tcpStream = n->conn.s;
  q->a[i].pb.t.csParam.send.wdsPtr = (Ptr)q->wds[i];
  q->a[i].pb.t.csParam.send.pushFlag = 1;
  start(&q->a[i], TCPSend);
  UNLOCK(n);
  return (long)len;
}

/* Waits until the sends behind have ended, before one that waits itself. */
static int send_settled(struct sock *k) {
  struct inet *n = k->impl;
  struct waiter w;
  int busy, bad;
  if (!n->out)
    return 1;
  wait_begin(&w, k);
  for (;;) {
    LOCK(n);
    snd_harvest(n);
    busy = n->out->count;
    bad = !busy && snd_failed(k);
    UNLOCK(n);
    if (!busy || k->aborted)
      break;
    wait_step(&w, 0);
  }
  wait_end(&w);
  if (busy)
    errno = EBADF;
  return !busy && !bad;
}
#endif

/* Sends bytes on a TCP connection, or one datagram from a UDP socket. */
static long inet_send(struct sock *k, const void *buf, size_t len, int nonblock, const struct sockaddr *to,
                      socklen_t tolen) {
  struct inet *n = k->impl;
  size_t sent = 0;
  if (k->aborted) {
    errno = EBADF;
    return -1;
  }
  if (k->type == SOCK_DGRAM) {
    UDPiopb pb;
    wdsEntry wds[2];
    ip_addr host = k->peer_host;
    unsigned short port = k->peer_port;
    OSErr err;
    if (to && in_addr_of(to, tolen, &host, &port) < 0)
      return -1;
    if (!to && !k->connected) {
      errno = EDESTADDRREQ;
      return -1;
    }
    if (len > 65507) {
      errno = EMSGSIZE;
      return -1;
    }
    if (udp_open(k) < 0)
      return -1;
    wds[0].length = (uint16_t)len;
    wds[0].ptr = (Ptr)buf;
    wds[1].length = 0;
    memset(&pb, 0, sizeof pb);
    pb.udpStream = n->us;
    pb.csParam.send.remoteHost = host;
    pb.csParam.send.remotePort = port;
    pb.csParam.send.wdsPtr = (Ptr)wds;
    pb.csParam.send.checkSum = 1;
    err = call(&pb, udpWrite);
    if (err != noErr) {
      errno = tcp_errno(err);
      return -1;
    }
    return (long)len;
  }
  connect_look(k, nonblock ? 0 : CONNECT_US);
  if (!k->connected) {
    errno = k->connecting ? EAGAIN : ENOTCONN;
    return -1;
  }
  if (k->wrshut) {
    errno = EPIPE;
    return -1;
  }
#if defined(__powerpc__)
  if (ENGINE()) {
    if (nonblock)
      return send_behind(k, buf, len);
    if (!send_settled(k))
      return -1;
  }
#else
  (void)nonblock;
#endif
  while (sent < len) {
    TCPiopb pb;
    wdsEntry wds[2];
    size_t part = len - sent > SEGMENT ? SEGMENT : len - sent;
    OSErr err;
    wds[0].length = (uint16_t)part;
    wds[0].ptr = (Ptr)buf + sent;
    wds[1].length = 0;
    memset(&pb, 0, sizeof pb);
    pb.tcpStream = n->conn.s;
    pb.csParam.send.wdsPtr = (Ptr)wds;
    pb.csParam.send.pushFlag = 1;
    err = call(&pb, TCPSend);
    if (err != noErr) {
      if (sent)
        return (long)sent;
      errno = k->aborted ? EBADF : tcp_errno(err);
      if (errno == ENOTCONN || errno == ECONNRESET)
        errno = EPIPE;
      return -1;
    }
    sent += part;
  }
  return (long)sent;
}

/* Tells if a TCP connection gives no more data: the other end closed
   it, or it is gone. */
static int at_end(TCPStatusPB *st, OSErr err) {
  if (err != noErr)
    return 1;
  switch (st->connectionState) {
  case TCPSEstablished:
  case TCPSFinWait1:
  case TCPSFinWait2:
  case TCPSSynReceived:
  case TCPSSynSent:
    return 0;
  default:
    return 1;
  }
}

/* Without completions: takes up to n bytes that MacTCP has for a connection
   into n->in. Gives the count, 0 at the end, or -1 (EAGAIN) when there are
   none. */
static long take_data(struct inet *n) {
  TCPStatusPB st;
  TCPiopb pb;
  OSErr err = status(n->conn.s, &st);
  size_t want = 1024 - n->inlen;
  if (err == noErr && st.amtUnreadData) {
    if (want > st.amtUnreadData)
      want = st.amtUnreadData;
    memset(&pb, 0, sizeof pb);
    pb.tcpStream = n->conn.s;
    pb.csParam.receive.rcvBuff = n->in + n->inlen;
    pb.csParam.receive.rcvBuffLen = (uint16_t)want;
    pb.csParam.receive.commandTimeoutValue = 1;
    err = call(&pb, TCPRcv);
    if (err == noErr) {
      n->inlen += pb.csParam.receive.rcvBuffLen;
      return pb.csParam.receive.rcvBuffLen;
    }
  }
  if (at_end(&st, err))
    return 0;
  errno = EAGAIN;
  return -1;
}

/* With completions: takes the result of the TCPRcv in progress if it has
   ended, and starts one when nothing is buffered (lk held). */
static void rcv_harvest(struct inet *n) {
  if (n->rcv_posted && finished(&n->rcv)) {
    OSErr err = n->rcv.pb.t.ioResult;
    TR(5, n->k, (unsigned short)err << 16 | n->rcv.pb.t.csParam.receive.rcvBuffLen);
    n->rcv_posted = 0;
    if (err == noErr) {
      n->inoff = 0;
      n->inlen = n->rcv.pb.t.csParam.receive.rcvBuffLen;
    } else {
      /* connectionClosing: the other end closed; the others (an abort, a
         reset): the connection is gone. Reads give the end, as they do
         without completions. */
      n->eof = 1;
    }
  }
}

static void rcv_post(struct inet *n) {
  if (n->rcv_posted || n->eof || n->inlen > n->inoff || !n->conn.s)
    return;
  memset(&n->rcv.pb.t.csParam, 0, sizeof n->rcv.pb.t.csParam);
  n->rcv.pb.t.tcpStream = n->conn.s;
  n->rcv.pb.t.csParam.receive.rcvBuff = n->in;
  n->rcv.pb.t.csParam.receive.rcvBuffLen = INBUF;
  n->rcv.pb.t.csParam.receive.commandTimeoutValue = 0; /* none */
  n->inoff = n->inlen = 0;
  n->rcv_posted = 1;
  TR(4, n->k, &n->rcv);
  start(&n->rcv, TCPRcv);
}

/* Receives bytes from a TCP connection, or one datagram on a UDP socket. */
static long inet_recv(struct sock *k, void *buf, size_t len, int nonblock, int peek, struct sockaddr *from,
                      socklen_t *fromlen) {
  struct inet *n = k->impl;
  unsigned long long deadline = k->rcvtimeo ? now_us() + (unsigned long long)k->rcvtimeo * 1000 : 0;
  struct waiter w;
  long r = -1;
  if (k->type == SOCK_DGRAM) {
    size_t got;
    int have = 0;
    if (udp_open(k) < 0)
      return -1;
    wait_begin(&w, k);
    for (;;) {
      if (k->aborted) {
        errno = EBADF;
        break;
      }
      if (k->rdshut) {
        r = 0;
        break;
      }
      LOCK(n);
      udp_read(n);
      if (finished(&n->ur)) {
        have = 1;
        break; /* with lk */
      }
      UNLOCK(n);
      if (nonblock || (deadline && now_us() >= deadline)) {
        errno = EAGAIN;
        break;
      }
      if (wait_or_signal(&w, deadline))
        break;
    }
    wait_end(&w);
    if (!have)
      return r;
    if (n->ur.pb.u.ioResult != noErr) {
      n->reading = 0;
      UNLOCK(n);
      errno = tcp_errno(n->ur.pb.u.ioResult);
      return -1;
    }
    got = n->ur.pb.u.csParam.receive.rcvBuffLen;
    if (got > len)
      got = len;
    memcpy(buf, n->ur.pb.u.csParam.receive.rcvBuff, got);
    if (from && fromlen) {
      struct sockaddr_in in;
      memset(&in, 0, sizeof in);
      in.sin_family = AF_INET;
      in.sin_addr.s_addr = n->ur.pb.u.csParam.receive.remoteHost;
      in.sin_port = n->ur.pb.u.csParam.receive.remotePort;
      memcpy(from, &in, *fromlen < sizeof in ? *fromlen : sizeof in);
      *fromlen = sizeof in;
    }
    if (!peek) {
      UDPiopb pb;
      Ptr rb = n->ur.pb.u.csParam.receive.rcvBuff;
      n->reading = 0;
      UNLOCK(n);
      memset(&pb, 0, sizeof pb);
      pb.udpStream = n->us;
      pb.csParam.receive.rcvBuff = rb;
      call(&pb, udpBfrReturn);
      LOCK(n);
      udp_read(n);
    }
    UNLOCK(n);
    return (long)got;
  }
  connect_look(k, nonblock ? 0 : CONNECT_US);
  if (!k->connected) {
    errno = k->aborted ? EBADF : k->connecting ? EAGAIN : ENOTCONN;
    return -1;
  }
  if (len == 0)
    return 0;
  TR(3, k, len);
  wait_begin(&w, k);
  for (;;) {
    if (k->aborted) {
      errno = EBADF;
      break;
    }
    if (k->rdshut) {
      r = 0;
      break;
    }
    if (ENGINE()) {
      LOCK(n);
      rcv_harvest(n);
      if (n->inlen > n->inoff) {
        size_t got = n->inlen - n->inoff;
        if (got > len)
          got = len;
        memcpy(buf, n->in + n->inoff, got);
        if (!peek) {
          n->inoff += got;
          if (n->inoff == n->inlen)
            n->inoff = n->inlen = 0;
        }
        UNLOCK(n);
        r = (long)got;
        break;
      }
      if (n->eof) {
        UNLOCK(n);
        r = 0;
        break;
      }
      rcv_post(n);
      UNLOCK(n);
    } else {
      long got = n->inlen ? (long)n->inlen : take_data(n);
      if (got == 0) {
        r = 0;
        break;
      }
      if (got > 0) {
        if (len > n->inlen)
          len = n->inlen;
        memcpy(buf, n->in, len);
        if (!peek) {
          memmove(n->in, n->in + len, n->inlen - len);
          n->inlen -= len;
        }
        r = (long)len;
        break;
      }
    }
    if (nonblock || (deadline && now_us() >= deadline)) {
      errno = EAGAIN;
      break;
    }
    if (wait_or_signal(&w, deadline))
      break;
  }
  wait_end(&w);
  TR(10, k, r);
  if (r > 0 && from && fromlen)
    __mac_sock_name(k, 1, from, fromlen);
  return r;
}

/* Gives the poll events that are ready on an IP socket. */
static short inet_ready(struct sock *k) {
  struct inet *n = k->impl;
  linger_look();
  TCPStatusPB st;
  OSErr err;
  short r;
  if (k->aborted)
    return POLLNVAL;
  if (k->type == SOCK_DGRAM) {
    r = POLLOUT;
    if (n->us) {
      LOCK(n);
      udp_read(n);
      if (finished(&n->ur))
        r |= POLLIN;
      UNLOCK(n);
    }
    if (k->rdshut)
      r |= POLLIN;
    return r;
  }
  if (k->listening) {
    if (k->lclosed)
      return POLLIN | POLLERR;
    relisten(k);
    LOCK(n);
    r = accepted(n) >= 0 ? POLLIN : 0;
    UNLOCK(n);
    return r;
  }
  if (k->connecting) {
    if (!finished(&n->conn.a))
      return 0;
    __mac_sock_connected(k);
    if (k->error)
      return POLLOUT | POLLERR;
    /* connected: go on, so that a wait for bytes starts to read */
  }
  if (!k->connected)
    return k->error ? POLLERR : POLLOUT | POLLHUP;
  if (ENGINE()) {
    LOCK(n);
    rcv_harvest(n);
#if defined(__powerpc__)
    snd_harvest(n);
#endif
#if defined(__powerpc__)
    r = k->wrshut || !snd_room(n) ? 0 : POLLOUT;
#else
    r = k->wrshut ? 0 : POLLOUT;
#endif
    if (n->inlen > n->inoff || n->eof || k->rdshut)
      r |= POLLIN;
    else
      rcv_post(n);
    UNLOCK(n);
    return r;
  }
  if (n->inlen || k->rdshut)
    return POLLIN | (k->wrshut ? 0 : POLLOUT);
  err = status(n->conn.s, &st);
  if (err != noErr)
    return POLLIN | POLLHUP;
  if (st.amtUnreadData)
    return POLLIN | POLLOUT;
  if (at_end(&st, err))
    return POLLIN | POLLOUT | (st.connectionState == TCPSClosed ? POLLHUP : 0);
  return k->wrshut ? 0 : POLLOUT;
}

/* Gives the number of bytes that a read can get now. */
static long inet_nread(struct sock *k) {
  struct inet *n = k->impl;
  TCPStatusPB st;
  long r;
  if (k->type == SOCK_DGRAM) {
    if (n->us && n->reading && finished(&n->ur) && n->ur.pb.u.ioResult == noErr)
      return n->ur.pb.u.csParam.receive.rcvBuffLen;
    return 0;
  }
  if (!k->connected)
    return 0;
  if (ENGINE()) {
    LOCK(n);
    rcv_harvest(n);
    r = (long)(n->inlen - n->inoff);
    UNLOCK(n);
    return r;
  }
  if (status(n->conn.s, &st) != noErr)
    return (long)n->inlen;
  return (long)(n->inlen + st.amtUnreadData);
}

/* Ends the sending side of a TCP connection (TCPClose), stops reads (and
   wakes the readers), or shuts a listener down: its waiting streams are
   aborted and accept gives EINVAL. */
static int inet_shutdown(struct sock *k, int how) {
  struct inet *n = k->impl;
  int i;
  if (k->type == SOCK_STREAM && k->listening) {
    k->lclosed = 1;
    wake(k);
    for (i = 0; i < n->npend; i++)
      if (n->pend[i].s && !finished(&n->pend[i].a))
        tcp_abort(n->pend[i].s);
    return 0;
  }
  if (k->type == SOCK_STREAM)
    connect_look(k, 0);
  if (k->type == SOCK_STREAM && !k->connected) {
    errno = ENOTCONN;
    return -1;
  }
  if (how == SHUT_RD || how == SHUT_RDWR) {
    k->rdshut = 1;
    wake(k);
  }
  if ((how == SHUT_WR || how == SHUT_RDWR) && !k->wrshut && k->type == SOCK_STREAM) {
    k->wrshut = 1;
    LOCK(n);
    memset(&n->closepb.pb.t, 0, sizeof n->closepb.pb.t);
    n->closepb.pb.t.tcpStream = n->conn.s;
    start(&n->closepb, TCPClose);
    n->closing = 1;
    UNLOCK(n);
  }
  return 0;
}

/* The last descriptor was closed while other threads are in calls on the
   socket: wake them (they give EBADF), and end the calls in progress. */
static void inet_abort(struct sock *k) {
  struct inet *n = k->impl;
  int i;
  k->aborted = 1;
  wake(k);
  if (k->type != SOCK_STREAM)
    return;
  if (n->conn.s)
    tcp_abort(n->conn.s);
  for (i = 0; i < n->npend; i++)
    if (n->pend[i].s && !finished(&n->pend[i].a))
      tcp_abort(n->pend[i].s);
}

/* Takes n off the live list (GLOCK held). */
static void unlist_locked(struct inet *n) {
  struct inet **p;
  for (p = &live; *p; p = &(*p)->next)
    if (*p == n) {
      *p = n->next;
      break;
    }
}

#if defined(__powerpc__)
/* A socket that was closed while the other end had not closed yet. MacTCP's
   TCPRelease then sends a reset, and the other end loses what it has not read
   (a program that sends and closes at once: all of it). So the stream stays,
   closed for the program, until the other end closes too, for LINGER_US at
   most; the next socket call that makes or closes one looks (linger_reap),
   and so does exit. */
#define LINGER_US 30000000ULL
#define LINGER_EXIT_US 10000000ULL
enum { LG_NONE, LG_WAITS, LG_TAKEN };
static volatile int lingering;

/* Tells if a closed connection may still have bytes that the other end has
   not got or not read. */
static int unread(struct inet *n) {
  TCPStatusPB st;
  if (!finished(&n->closepb))
    return 1; /* not all has been sent */
  if (status(n->conn.s, &st) != noErr || st.amtUnreadData)
    return 0; /* with bytes for this end that nobody will read: a reset is right */
  switch (st.connectionState) {
  case TCPSFinWait1:
  case TCPSFinWait2:
  case TCPSClosing:
  case TCPSLastAck:
    return 1;
  default:
    return 0;
  }
}

static void unlist_locked(struct inet *n);
static void sock_free(struct sock *k);

/* Releases the closed sockets whose other end is done, or whose time is up. */
static void linger_reap(void) {
  static unsigned passes;
  unsigned pass;
  struct inet *n;
  if (!__atomic_load_n(&lingering, __ATOMIC_ACQUIRE) || !net_enter())
    return;
  pass = __atomic_add_fetch(&passes, 1, __ATOMIC_RELAXED);
  for (;;) {
    struct sock *k;
    struct apb *more[2 + NSEND];
    int ok, i, count = 2;
    GLOCK();
    for (n = live; n; n = n->next)
      if (n->linger == LG_WAITS && (int)(n->pass - pass) < 0) /* not one of a later pass: two threads may be here */
        break;
    if (n) {
      n->linger = LG_TAKEN;
      n->pass = pass;
    }
    GUNLOCK();
    if (!n)
      break;
    if (now_us() < n->linger_end && unread(n)) {
      GLOCK();
      n->linger = LG_WAITS;
      GUNLOCK();
      continue;
    }
    k = n->k;
    more[0] = &n->rcv;
    more[1] = &n->closepb;
    for (i = 0; n->out && i < NSEND; i++)
      more[count++] = &n->out->a[i];
    ok = release_with(&n->conn, more, count);
    __atomic_sub_fetch(&lingering, 1, __ATOMIC_ACQ_REL);
    GLOCK();
    if (EXITING())
      ok = 0;
    if (ok)
      unlist_locked(n);
    GUNLOCK();
    if (ok) {
      free(n->out);
      free(n);
      sock_free(k);
    }
  }
  net_leave();
}

static void linger_look(void) {
  static volatile unsigned long last; /* microseconds */
  unsigned long now;
  if (!__atomic_load_n(&lingering, __ATOMIC_ACQUIRE))
    return;
  now = (unsigned long)now_us();
  if (now - last >= 50000) {
    last = now;
    linger_reap();
  }
}

/* The last touch of the thread that closed the socket. */
static void linger_start(struct sock *k) {
  struct inet *n = k->impl;
  n->linger_end = now_us() + LINGER_US;
  __atomic_add_fetch(&lingering, 1, __ATOMIC_ACQ_REL);
  GLOCK();
  n->linger = LG_WAITS;
  GUNLOCK();
}
#endif

/* Releases the MacTCP streams of an IP socket. No other thread is in its
   calls any more (fd.c). */
static void inet_close(struct sock *k) {
  struct inet *n = k->impl;
  int i, ok = 1;
  if (!net_enter()) {
    k->leaked = 1; /* exit ends its streams; nothing is freed any more */
    return;
  }
  GLOCK();
  set_bound(k, 0);
  GUNLOCK();
  if (k->type == SOCK_DGRAM) {
    if (n->us) {
      UDPiopb pb;
      memset(&pb, 0, sizeof pb);
      pb.udpStream = n->us;
      call(&pb, udpRelease);       /* ends the read in progress */
      if (n->reading && !settle(&n->ur, 5000))
        ok = 0;
      else
        free(n->ubuf);
    }
  } else {
    for (i = 0; i < n->npend; i++)
      if (!release(&n->pend[i]))
        ok = 0;
    if (n->conn.s) {
      struct apb *more[2 + NSEND];
      int count = 2;
      if (k->connected && !k->wrshut && !k->aborted)
        inet_shutdown(k, SHUT_WR);
#if defined(__powerpc__)
      if (ENGINE() && n->closing && !k->aborted && !EXITING() && unread(n)) {
        k->lingers = 1; /* sock_close hands it to linger_reap */
        net_leave();
        return;
      }
#endif
      if (n->closing && !k->aborted) {
        /* Let MacTCP send what is left, for up to 10 seconds. */
        unsigned long long end = now_us() + 10000000ULL;
        struct waiter w;
        wait_begin(&w, k);
        while (!finished(&n->closepb) && now_us() < end && !EXITING())
          wait_step(&w, end);
        wait_end(&w);
      }
      more[0] = &n->rcv;
      more[1] = &n->closepb;
      for (i = 0; n->out && i < NSEND; i++)
        more[count++] = &n->out->a[i];
      if (!release_with(&n->conn, more, count))
        ok = 0;
    }
  }
  /* Unlisted and freed only while exit has not begun (under GLOCK, as exit
     takes its list): a socket exit has listed is never freed. */
  GLOCK();
  if (EXITING())
    ok = 0;
  else
    unlist_locked(n);
  GUNLOCK();
  net_leave();
  if (!ok) {
    /* A call of the driver did not end (or exit has the socket): its memory
       must stay. */
    k->leaked = 1;
    return;
  }
  free(n->out);
  free(n);
}

/* The exit of a program whose threads used completions (mp.h, exit.c):
   ends every socket's calls and streams, so that no completion routine or
   deferred task runs after the program is gone. The main thread, once.
   Threads that wait on a socket wake with an error. */
void __mac_sock_exit(void) {
#if defined(__powerpc__)
  struct inet *n;
  unsigned long long end;
  int i, again;
  if (!engine_used)
    return;
  /* 0. What closed sockets have sent gets to the other end first. */
  end = now_us() + LINGER_EXIT_US;
  for (linger_reap(); __atomic_load_n(&lingering, __ATOMIC_ACQUIRE) && now_us() < end; linger_reap())
    __mac_wait();
  /* 1. No thread starts a call, makes a stream, or frees a socket from now
     on (net_enter fails). Wake every waiter, so that threads in a wait
     (recv, accept, a graceful close) come back with an error; then wait
     for the sections already begun, which end without waiting for the
     network (each is at most a few synchronous calls). */
  __atomic_store_n(&net_exiting, 1, __ATOMIC_SEQ_CST);
  GLOCK();
  for (n = live; n; n = n->next) {
    n->k->aborted = 1;
    wake(n->k);
  }
  GUNLOCK();
  end = now_us() + 2000000ULL;
  while (__atomic_load_n(&net_busy, __ATOMIC_SEQ_CST) && now_us() < end)
    __mac_wait();
  /* 2. The list is now fixed: inet_new adds and inet_close removes only
     under GLOCK while net_exiting is clear, so taking GLOCK once orders
     this walk after the last change. */
  GLOCK();
  GUNLOCK();
  for (n = live; n; n = n->next) {
    struct sock *k = n->k;
    wake(k);
    if (k->type == SOCK_DGRAM) {
      if (n->us) {
        UDPiopb pb;
        memset(&pb, 0, sizeof pb);
        pb.udpStream = n->us;
        call(&pb, udpRelease);
        n->us = 0;
      }
      continue;
    }
    if (n->conn.s)
      tcp_abort(n->conn.s);
    for (i = 0; i < n->npend; i++)
      if (n->pend[i].s)
        tcp_abort(n->pend[i].s);
  }
  /* 3. At most 2 seconds for the calls in progress to end (their
     completion routines run), then release the streams. */
  end = now_us() + 2000000ULL;
  do {
    again = 0;
    for (n = live; n; n = n->next) {
      again |= !finished(&n->conn.a) || !finished(&n->rcv) || !finished(&n->closepb) ||
               !finished(&n->ur);
      for (i = 0; i < n->npend; i++)
        again |= !finished(&n->pend[i].a);
      for (i = 0; n->out && i < NSEND; i++)
        again |= !finished(&n->out->a[i]);
    }
    if (again) {
      __mac_wait();
      /* an abort can have come too early (release_with) */
      for (n = live; n; n = n->next)
        for (i = 0; i < n->npend; i++)
          if (n->pend[i].s && !finished(&n->pend[i].a))
            tcp_abort(n->pend[i].s);
    }
  } while (again && now_us() < end);
  for (n = live; n; n = n->next) {
    TCPiopb pb;
    if (n->conn.s) {
      memset(&pb, 0, sizeof pb);
      pb.tcpStream = n->conn.s;
      call(&pb, TCPRelease);
      n->conn.s = 0;
    }
    for (i = 0; i < n->npend; i++)
      if (n->pend[i].s) {
        memset(&pb, 0, sizeof pb);
        pb.tcpStream = n->pend[i].s;
        call(&pb, TCPRelease);
        n->pend[i].s = 0;
      }
  }
  /* 4. The spares (no thread takes one any more: new_stream fails once
     exit has begun). One still being made gets up to 2 seconds; if its
     TCPCreate has not ended then, the stream is left (its block and buffer
     are never freed). */
  end = now_us() + 2000000ULL;
  for (i = 0; i < SPARE; i++) {
    TCPiopb pb;
    while (spare[i].state == SP_MAKING && spare[i].pb.ioResult > 0 && now_us() < end)
      __mac_wait();
    if (spare[i].state == SP_MAKING && spare[i].pb.ioResult == noErr) {
      spare[i].s = spare[i].pb.tcpStream;
      spare[i].state = SP_READY;
    }
    if (spare[i].state != SP_READY)
      continue;
    memset(&pb, 0, sizeof pb);
    pb.tcpStream = spare[i].s;
    call(&pb, TCPRelease);
    spare[i].s = 0;
    spare[i].state = SP_EMPTY;
  }
#endif
}

/* Gives the local or the peer address of an IP socket. */
static int inet_name(struct sock *k, int peer, struct sockaddr *a, socklen_t *len) {
  struct sockaddr_in in;
  struct inet *n = k->impl;
  memset(&in, 0, sizeof in);
  in.sin_family = AF_INET;
  /* An accept on this Mac can return a moment before the connect knows of it:
     getpeername just after it must not fail. */
  if (k->type == SOCK_STREAM && !k->listening)
    connect_look(k, peer ? 200000 : 0);
  if (peer) {
    if (!k->connected) {
      errno = ENOTCONN;
      return -1;
    }
    in.sin_addr.s_addr = k->peer_host;
    in.sin_port = k->peer_port;
  } else {
    if (k->type == SOCK_STREAM && k->connected && n->conn.s) {
      TCPStatusPB st;
      if (status(n->conn.s, &st) == noErr) {
        k->host = st.localHost;
        k->port = st.localPort;
      }
    }
    in.sin_addr.s_addr = k->host;
    in.sin_port = k->port;
  }
  memcpy(a, &in, *len < sizeof in ? *len : sizeof in);
  *len = sizeof in;
  return 0;
}

static const struct proto inet_proto = {
    inet_bind, inet_listen, inet_accept, inet_connect, inet_send,
    inet_recv, inet_ready, inet_nread, inet_shutdown, inet_close, inet_name};

/* Makes the AF_INET part of a socket. */
static int inet_new(struct sock *k) {
  struct inet *n;
  int i;
  if (driver() < 0)
    return -1;
#if defined(__powerpc__)
  linger_reap();
#endif
  k->impl = n = calloc(1, sizeof(struct inet));
  if (!n) {
    errno = ENOBUFS;
    return -1;
  }
  n->k = k;
  n->conn.a.k = n->closepb.k = n->rcv.k = n->ur.k = k;
  for (i = 0; i < MAX_PENDING; i++)
    n->pend[i].a.k = k;
  k->proto = &inet_proto;
  GLOCK();
  if (EXITING()) {
    GUNLOCK();
    free(n);
    k->impl = NULL;
    errno = ENETDOWN;
    return -1;
  }
  n->next = live;
  live = n;
  GUNLOCK();
  return 0;
}

/* ------------------------------------------------------------------ */
/* The descriptors */

/* Reads from a socket descriptor (read). */
static long sock_read(void *obj, void *buf, size_t n, int nonblock) {
  struct sock *k = obj;
  return k->proto->recv(k, buf, n, nonblock, 0, NULL, NULL);
}

/* Writes to a socket descriptor (write). */
static long sock_write(void *obj, const void *buf, size_t n, int nonblock) {
  struct sock *k = obj;
  return k->proto->send(k, buf, n, nonblock, NULL, 0);
}

/* Gives the poll events of a socket descriptor. */
static short sock_ready(void *obj) {
  struct sock *k = obj;
  return k->proto->ready(k);
}

/* Frees a socket once no completion routine is using it (unless leaked:
   a call that could not be stopped still names it). */
static void sock_free(struct sock *k) {
  if (k->leaked)
    return;
  while (k->cb) {
#if defined(__powerpc__)
    if (__mac_mp_on_task())
      MPYield();
#endif
  }
  free(k);
}

/* Closes a socket descriptor and releases the socket. */
static int sock_close(void *obj) {
  struct sock *k = obj;
  k->proto->close(k);
#if defined(__powerpc__)
  if (k->lingers)
    linger_start(k); /* linger_reap frees it */
  else
    sock_free(k);
  linger_reap();
#else
  sock_free(k);
#endif
  return 0;
}

/* Gives the bytes that a socket descriptor can read now (FIONREAD). */
static long sock_nread(void *obj) {
  struct sock *k = obj;
  return k->proto->nread(k);
}

/* A task may make the calls of an AF_INET socket itself in MP mode with
   __mac_mp_net, and those of a pair always; other AF_UNIX sockets use the
   PPC Toolbox, the main thread's. */
static int sock_direct(void *obj) {
  struct sock *k = obj;
  if (k->pair)
    return 1;
  return ENGINE() && k->family == AF_INET;
}

static void sock_abort(void *obj) {
  struct sock *k = obj;
  if (k->family == AF_INET) {
    inet_abort(k);
  } else {
    k->aborted = 1;
    wake(k);
  }
}

static int sock_watch(void *obj, unsigned long sem, int on) {
#if defined(__powerpc__)
  struct sock *k = obj;
  if (!on) {
    watch_del(k, sem);
    return 1;
  }
  if (k->pair)
    return 0;                   /* nobody signals it: the waiter looks again and again */
  return watch_add(k, sem);
#else
  (void)obj;
  (void)sem;
  (void)on;
  return 0;
#endif
}

static unsigned long long sock_again(void *obj) {
  struct sock *k = obj;
  return k->family == AF_INET && k->type == SOCK_STREAM && k->listening ? relisten(k) : 0;
}

static const struct __mac_fd_ops sock_ops = {sock_read, sock_write, sock_ready, sock_close, sock_nread,
                                             S_IFSOCK, sock_direct, sock_abort, sock_watch, sock_again};

/* Gives the socket of fd and keeps it until sock_put (it stays also if
   another thread closes fd meanwhile), or NULL with errno set (ENOTSOCK
   or EBADF). */
static struct sock *sock_of(int fd, int *nonblock, void **h) {
  int flags;
  struct sock *k = __mac_fd_get(fd, &sock_ops, &flags, h);
  if (k && nonblock)
    *nonblock = (flags & O_NONBLOCK) != 0;
  return k;
}

static void sock_put(void *h) { __mac_fd_put(h); }

/* Gives a descriptor for a new socket, or -1. */
static int new_fd(struct sock *k, int flags) { /* SOCK_NONBLOCK, SOCK_CLOEXEC */
  int fd = __mac_fd_new(&sock_ops, k,
                        O_RDWR | (flags & SOCK_NONBLOCK ? O_NONBLOCK : 0) | (flags & SOCK_CLOEXEC ? O_CLOEXEC : 0));
  if (fd < 0) {
    k->proto->close(k);
    sock_free(k);
  }
  return fd;
}

/* Makes a socket: AF_INET over MacTCP, or AF_UNIX over the PPC Toolbox. */
int socket(int domain, int type, int protocol) {
  struct sock *k;
  int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
  int r;
  if (domain != AF_INET && domain != AF_UNIX) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  if (base != SOCK_STREAM && (base != SOCK_DGRAM || domain != AF_INET)) {
    errno = EPROTONOSUPPORT;
    return -1;
  }
  if (protocol && protocol != (base == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP)) {
    errno = EPROTONOSUPPORT;
    return -1;
  }
  k = calloc(1, sizeof *k);
  if (!k) {
    errno = ENOBUFS;
    return -1;
  }
  k->family = domain;
  k->type = base;
  r = domain == AF_INET ? inet_new(k) : __mac_unix_new(k);
  if (r < 0) {
    free(k);
    return -1;
  }
  return new_fd(k, type);
}

/* Makes two connected AF_UNIX stream sockets (sockpair.c). */
int socketpair(int domain, int type, int protocol, int sv[2]) {
  struct sock *a, *b;
  int base = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (domain != AF_UNIX) {
    errno = domain == AF_INET ? EOPNOTSUPP : EAFNOSUPPORT;
    return -1;
  }
  if (base != SOCK_STREAM || protocol) {
    errno = EPROTONOSUPPORT;
    return -1;
  }
  a = calloc(1, sizeof *a);
  b = calloc(1, sizeof *b);
  if (!a || !b) {
    free(a);
    free(b);
    errno = ENOBUFS;
    return -1;
  }
  a->family = b->family = AF_UNIX;
  a->type = b->type = base;
  if (__mac_pair_new(a, b) < 0) {
    free(a);
    free(b);
    return -1;
  }
  sv[0] = new_fd(a, type);
  if (sv[0] < 0) {
    int e = errno;
    sock_close(b);
    errno = e;
    return -1;
  }
  sv[1] = new_fd(b, type);
  if (sv[1] < 0) {
    int e = errno;
    close(sv[0]);
    errno = e;
    return -1;
  }
  return 0;
}

/* The socket that a parent gave this program, under the number it has there. */
int __mac_pair_import(const struct sh_obj *in, const struct sh_obj *out) {
  struct sock *k = calloc(1, sizeof *k);
  if (!k)
    return -1;
  k->family = AF_UNIX;
  k->type = SOCK_STREAM;
  if (__mac_pair_join(k, in->p, out->p) < 0) {
    free(k);
    return -1;
  }
  if (__mac_fd_new_at(&sock_ops, k, O_RDWR | (in->flags & 1 ? O_NONBLOCK : 0), SH_SOCKET_FD(in->flags)) < 0) {
    free(k->impl);              /* the caller gives the pipes back */
    free(k);
    return -1;
  }
  return 0;
}

/* Gives an address to a socket. */
int bind(int fd, const struct sockaddr *a, socklen_t len) {
  void *h;
  struct sock *k = sock_of(fd, NULL, &h);
  int r;
  if (!k)
    return -1;
  if (!a) {
    errno = EINVAL;
    r = -1;
  } else {
    r = k->proto->bind(k, a, len);
  }
  sock_put(h);
  return r;
}

/* Starts to wait for connections on a socket. */
int listen(int fd, int backlog) {
  void *h;
  struct sock *k = sock_of(fd, NULL, &h);
  int r = 0;
  if (!k)
    return -1;
  if (k->proto->listen(k, backlog) < 0)
    r = -1;
  else
    k->listening = 1;
  sock_put(h);
  return r;
}

/* Takes a waiting connection, with SOCK_NONBLOCK and SOCK_CLOEXEC flags. */
int accept4(int fd, struct sockaddr *a, socklen_t *len, int flags) {
  int nonblock, r;
  void *h;
  struct sock *k = sock_of(fd, &nonblock, &h), *c;
  if (!k)
    return -1;
  if (!k->listening) {
    sock_put(h);
    errno = EINVAL;
    return -1;
  }
  c = calloc(1, sizeof *c);
  if (!c) {
    sock_put(h);
    errno = ENOBUFS;
    return -1;
  }
  c->family = k->family;
  c->type = k->type;
  if ((k->family == AF_INET ? inet_new(c) : __mac_unix_new(c)) < 0) {
    sock_put(h);
    free(c);
    return -1;
  }
  if (k->proto->accept(k, c, nonblock) < 0) {
    int e = errno;
    sock_put(h);
    c->proto->close(c);
    sock_free(c);
    errno = e;
    return -1;
  }
  sock_put(h);
  r = new_fd(c, flags);
  if (r >= 0 && a && len)
    c->proto->name(c, 1, a, len);
  return r;
}

/* Takes a waiting connection. */
int accept(int fd, struct sockaddr *a, socklen_t *len) { return accept4(fd, a, len, 0); }

/* Connects a socket to an address. */
int connect(int fd, const struct sockaddr *a, socklen_t len) {
  int nonblock, r;
  void *h;
  struct sock *k = sock_of(fd, &nonblock, &h);
  if (!k)
    return -1;
  if (!a) {
    errno = EINVAL;
    r = -1;
  } else {
    r = k->proto->connect(k, a, len, nonblock);
  }
  sock_put(h);
  return r;
}

/* Sends bytes, to an address for a datagram socket. */
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len) {
  int nonblock;
  long r;
  void *h;
  struct sock *k = sock_of(fd, &nonblock, &h);
  if (!k)
    return -1;
  if (flags & MSG_OOB) {
    errno = EOPNOTSUPP;
    r = -1;
  } else {
    r = k->proto->send(k, buf, n, nonblock || (flags & MSG_DONTWAIT), to, len);
  }
  sock_put(h);
  return r;
}

/* Sends bytes on a connected socket. */
ssize_t send(int fd, const void *buf, size_t n, int flags) { return sendto(fd, buf, n, flags, NULL, 0); }

/* Receives bytes, and the address of the sender. */
ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *len) {
  int nonblock;
  void *h;
  struct sock *k = sock_of(fd, &nonblock, &h);
  long got, total = 0;
  if (!k)
    return -1;
  if (flags & MSG_OOB) {
    sock_put(h);
    errno = EINVAL;           /* MacTCP gives no urgent data */
    return -1;
  }
  nonblock = nonblock || (flags & MSG_DONTWAIT);
  do {
    got = k->proto->recv(k, (char *)buf + total, n - total, nonblock, (flags & MSG_PEEK) != 0, from, len);
    if (got <= 0) {
      sock_put(h);
      return total ? total : got;
    }
    total += got;
  } while ((flags & MSG_WAITALL) && k->type == SOCK_STREAM && (size_t)total < n && !(flags & MSG_PEEK));
  sock_put(h);
  return total;
}

/* Receives bytes on a connected socket. */
ssize_t recv(int fd, void *buf, size_t n, int flags) { return recvfrom(fd, buf, n, flags, NULL, NULL); }

/* Sends the buffers of a message as one block. */
ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
  size_t total = 0, at = 0;
  char *joined;
  ssize_t r;
  int i;
  for (i = 0; i < msg->msg_iovlen; i++)
    total += msg->msg_iov[i].iov_len;
  joined = malloc(total ? total : 1);
  if (!joined) {
    errno = ENOBUFS;
    return -1;
  }
  for (i = 0; i < msg->msg_iovlen; i++) {
    memcpy(joined + at, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
    at += msg->msg_iov[i].iov_len;
  }
  r = sendto(fd, joined, total, flags, msg->msg_name, msg->msg_namelen);
  free(joined);
  return r;
}

/* Receives bytes into the buffers of a message. */
ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
  ssize_t r;
  if (msg->msg_iovlen < 1) {
    errno = EINVAL;
    return -1;
  }
  r = recvfrom(fd, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len, flags, msg->msg_name,
               msg->msg_name ? &msg->msg_namelen : NULL);
  msg->msg_controllen = 0;
  msg->msg_flags = 0;
  return r;
}

/* Ends one or both directions of a connection, or stops a listener. */
int shutdown(int fd, int how) {
  void *h;
  struct sock *k = sock_of(fd, NULL, &h);
  int r;
  if (!k)
    return -1;
  if (how < SHUT_RD || how > SHUT_RDWR) {
    errno = EINVAL;
    r = -1;
  } else {
    r = k->proto->shutdown(k, how);
  }
  sock_put(h);
  return r;
}

/* Gives an int option's value. */
static int put_int(void *value, socklen_t *len, int v) {
  if (!value || !len || *len < sizeof(int)) {
    errno = EINVAL;
    return -1;
  }
  *(int *)value = v;
  *len = sizeof(int);
  return 0;
}

/* Gives the value of a socket option. */
static int getsockopt_k(struct sock *k, int level, int name, void *value, socklen_t *len) {
  if (level == SOL_SOCKET) {
    switch (name) {
    case SO_ERROR: {
      int e = k->error;
      if (k->connecting && k->proto->ready(k) & POLLERR)
        e = k->error;
      k->error = 0;
      return put_int(value, len, e);
    }
    case SO_TYPE: return put_int(value, len, k->type);
    case SO_ACCEPTCONN: return put_int(value, len, k->listening);
    case SO_REUSEADDR: return put_int(value, len, k->reuse);
    case SO_KEEPALIVE: return put_int(value, len, k->keepalive);
    case SO_BROADCAST: return put_int(value, len, k->broadcast);
    case SO_RCVBUF: return put_int(value, len, TCP_BUFFER);
    case SO_SNDBUF: return put_int(value, len, SEGMENT);
    case SO_LINGER: {
      struct linger l = {0, 0};
      if (!value || !len || *len < sizeof l) {
        errno = EINVAL;
        return -1;
      }
      memcpy(value, &l, sizeof l);
      *len = sizeof l;
      return 0;
    }
    case SO_RCVTIMEO:
    case SO_SNDTIMEO: {
      struct timeval tv;
      long ms = name == SO_RCVTIMEO ? k->rcvtimeo : 0;
      if (!value || !len || *len < sizeof tv) {
        errno = EINVAL;
        return -1;
      }
      tv.tv_sec = ms / 1000;
      tv.tv_usec = (ms % 1000) * 1000;
      memcpy(value, &tv, sizeof tv);
      *len = sizeof tv;
      return 0;
    }
    }
  } else if (level == IPPROTO_TCP && name == TCP_NODELAY) {
    return put_int(value, len, 1);
  }
  errno = ENOPROTOOPT;
  return -1;
}

/* Sets a socket option. Some options that MacTCP does not have are
   accepted and ignored. */
static int setsockopt_k(struct sock *k, int level, int name, const void *value, socklen_t len) {
  int v = value && len >= sizeof(int) ? *(const int *)value : 0;
  if (level == SOL_SOCKET) {
    switch (name) {
    case SO_REUSEADDR: k->reuse = v; return 0;
    case SO_KEEPALIVE: k->keepalive = v; return 0;
    case SO_BROADCAST: k->broadcast = v; return 0;
    case SO_RCVBUF:
    case SO_SNDBUF:
    case SO_LINGER:
    case SO_OOBINLINE:
    case SO_SNDTIMEO:
      return 0;               /* MacTCP has fixed sizes; accepted */
    case SO_RCVTIMEO: {
      struct timeval tv;
      if (!value || len < sizeof tv) {
        errno = EINVAL;
        return -1;
      }
      memcpy(&tv, value, sizeof tv);
      k->rcvtimeo = tv.tv_sec * 1000 + tv.tv_usec / 1000;
      return 0;
    }
    }
  } else if (level == IPPROTO_TCP && name == TCP_NODELAY) {
    return 0;
  } else if (level == IPPROTO_IP && (name == IP_TOS || name == IP_TTL)) {
    return 0;
  }
  errno = ENOPROTOOPT;
  return -1;
}

/* Gives the value of a socket option. */
int getsockopt(int fd, int level, int name, void *value, socklen_t *len) {
  void *h;
  struct sock *k = sock_of(fd, NULL, &h);
  int r;
  if (!k)
    return -1;
  r = getsockopt_k(k, level, name, value, len);
  sock_put(h);
  return r;
}

/* Sets a socket option. */
int setsockopt(int fd, int level, int name, const void *value, socklen_t len) {
  void *h;
  struct sock *k = sock_of(fd, NULL, &h);
  int r;
  if (!k)
    return -1;
  r = setsockopt_k(k, level, name, value, len);
  sock_put(h);
  return r;
}

/* Gives the local or the peer address of a socket, for unix.c. */
int __mac_sock_name(struct sock *k, int peer, struct sockaddr *a, socklen_t *len) {
  return k->proto->name(k, peer, a, len);
}

static int name_of(int fd, int peer, struct sockaddr *a, socklen_t *len) {
  void *h;
  struct sock *k = sock_of(fd, NULL, &h);
  int r;
  if (!k)
    return -1;
  if (!a || !len) {
    errno = EINVAL;
    r = -1;
  } else {
    r = k->proto->name(k, peer, a, len);
  }
  sock_put(h);
  return r;
}

/* Gives the local address of a socket. */
int getsockname(int fd, struct sockaddr *a, socklen_t *len) { return name_of(fd, 0, a, len); }

/* Gives the address of the peer of a connected socket. */
int getpeername(int fd, struct sockaddr *a, socklen_t *len) { return name_of(fd, 1, a, len); }
