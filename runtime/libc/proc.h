/* Programs that start programs: what the parent (spawn.c), the
 * child (proc.c), the descriptors (fd.c) and the pipes (pipe.c) share.
 *
 * Mac OS has no fork, and no program is given arguments, descriptors or an
 * exit status. But all programs run in one address space, and a File
 * Manager reference number means the same file in all of them. So a parent
 * and its children share one table in the system heap (struct sh_table,
 * found with a Gestalt selector, made by the first program that needs it,
 * and kept until the Mac restarts):
 *
 *   a file      is its reference number and its position, both shared, as
 *               a POSIX file description is. The last program that closes
 *               it closes the file.
 *   a pipe      is a ring of bytes with a lock. An MP task reads and
 *               writes it itself, so the two ends run at the same time.
 *   the console stays the parent's: a child's output goes into a ring that
 *               the parent shows whenever it waits, and a child's read asks
 *               the parent for a line.
 *   a process   has the arguments, the environment, the current folder and
 *               the descriptors for the child, and its exit status for the
 *               parent.
 *
 * The rings and slots are never given back to the system heap, only used
 * again, so starting many programs does not fragment it.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MAC_PROC_H
#define MAC_PROC_H
#include <stddef.h>
#include <termios.h>
#include <Files.h>

/* 68k programs have tables of their own: their longs are 2-byte aligned, and
   their locks are no locks for the MP tasks of PowerPC programs. */
#if defined(__m68k__)
#define SH_SEL(ppc, m68k) (m68k)
#else
#define SH_SEL(ppc, m68k) (ppc)
#endif
#define SH_SELECTOR SH_SEL('cRpr', 'cR6r')
#define SH_MAGIC 0x63527031UL   /* 'cRp1': the layout below */
/* A 68k program can be built with 4-byte alignment (-malign-int): what
   programs share is the same for all. */
#if defined(__m68k__)
#pragma pack(push, 2)
#endif
enum { SH_PROCS = 32, SH_FILES = 96, SH_PIPES = 48, SH_CONS = 8, SH_FDS = 32, SH_OBJS = 16 };

struct sh_file {
  volatile long lk;             /* the position */
  volatile long refs;           /* descriptions that name it; 0: free */
  long pos;
  short ref;
};

struct sh_pipe {
  volatile long lk;
  volatile long readers, writers; /* descriptions of each end */
  volatile unsigned long head, len;
  unsigned long size;
  volatile long used;           /* 0: free */
  char *buf;
};

struct sh_con {
  volatile long used;
  volatile unsigned long owner; /* the program with the console; 0: gone */
  struct sh_pipe *out, *in;
  volatile long want;           /* a child waits for a line */
  volatile long eof;            /* the next read gives the end of the input */
};

enum { SH_NULL = 1, SH_FILE, SH_PIPE_R, SH_PIPE_W, SH_CONSOLE };
struct sh_obj {
  short kind;                   /* SH_... */
  volatile short held;          /* the child's reference is not given back yet */
  int flags;                    /* the open() flags */
  void *p;
};

enum { SH_LAUNCHED = 1, SH_ATTACHED, SH_EXITED };
struct sh_proc {
  volatile long state;          /* 0: free */
  unsigned long pid, parent;    /* the low longs of the serial numbers */
  unsigned long pid_high;
  volatile long status;         /* as waitpid gives it */
  volatile long sig;            /* a signal for the child, or 0 */
  volatile long launching;      /* the launch call has not come back */
  volatile long shown;          /* the child has shown a window */
  short vref;                   /* the current folder */
  long dir;
  int argc, envc;
  FSSpec app;                   /* its file, also when a copy of it runs */
  char *strings;                /* the arguments, then the environment */
  unsigned long strings_size;
  int nobjs;
  struct sh_obj objs[SH_OBJS];
  signed char fds[SH_FDS];      /* an index in objs, or -1 */
};

struct sh_table {
  unsigned long magic;
  volatile long lk;             /* the use of slots */
  struct sh_proc procs[SH_PROCS];
  struct sh_file files[SH_FILES];
  struct sh_pipe pipes[SH_PIPES];
  struct sh_con cons[SH_CONS];
#if defined(__m68k__)
  /* Counts the times that a program had too little memory to start another
     one: a program that waits gives back the code that it does not run. */
  volatile unsigned long wanted;
#endif
};

/* The terminals that programs make (openpty, pty.c). The programs on one see
   the struct sh_con; its settings and size are here. They have a table of
   their own, so that sh_table stays as programs built before know it. */
#define SH_PTY_SELECTOR SH_SEL('cRpt', 'cR6t')
#define SH_PTY_MAGIC 0x63527431UL /* 'cRt1' */
struct sh_pty {
  struct sh_con *volatile con;  /* NULL: free */
  volatile unsigned long owner; /* the program that made it */
  volatile long master;         /* its master descriptor is open */
  volatile long slaves;         /* the owner's own descriptors of the other side */
  volatile long flush;          /* the owner drops what was typed (TCSAFLUSH) */
  struct termios t;
  struct winsize size;
};
struct sh_ptys {
  unsigned long magic;
  struct sh_pty p[SH_CONS];
};
#if defined(__m68k__)
#pragma pack(pop)
_Static_assert(sizeof(struct termios) % 4 == 0, "the same for all programs");
#endif
/* The table, as __mac_sh_table. */
struct sh_ptys *__mac_sh_ptys(int make);
/* The terminal of a console, or NULL when it is another program's console
   window (any thread). */
struct sh_pty *__mac_pty_of(struct sh_con *c);
struct sh_pty *__mac_pty_new(void);
/* Frees it when neither side is open here. */
void __mac_pty_drop(struct sh_pty *p);
/* The functions of the master side once the program has made a terminal
   (NULL: it need not have pty.c). Its object starts with the struct sh_pty *. */
extern const struct __mac_fd_ops *__mac_pty_ops;
extern void (*__mac_pty_resized)(struct sh_pty *p); /* its new size is set */

/* spawn.c. A console with no programs, or NULL. */
struct sh_con *__mac_sh_new_con(void);
int __mac_sh_gone(unsigned long high, unsigned long low); /* has it ended? */
int __mac_con_busy(struct sh_con *c);   /* is a program on it? */
/* A signal for the programs on c, and for those they started without it. */
void __mac_con_signal(struct sh_con *c, int sig);

/* The programs that sleep while they wait for another one. A wait that only
   looked again and again at every tick cost the program that works a third
   of the processor (rustc under cargo, a shell, a server and a terminal:
   five programs, each switched to 60 times a second). So a wait that nobody
   answers sleeps longer and longer, and who changes something that another
   program may wait for (a ring, an exit, a signal) wakes the sleepers. A
   wake that comes just before the sleep begins can be lost: DOZE_MAX bounds
   what that costs. This table too is one of its own (see struct sh_ptys). */
#define SH_DOZE_SELECTOR SH_SEL('cRpz', 'cR6z')
#define SH_DOZE_MAGIC 0x63527A31UL /* 'cRz1' */
enum { SH_SLEEPERS = 64, DOZE_MAX = 12 /* ticks */ };
struct sh_doze {
  unsigned long magic;
  volatile unsigned long seq;   /* counts the changes */
  struct {
    volatile unsigned long pid; /* 0: free */
    volatile long asleep;
  } w[SH_SLEEPERS];
};
/* The ticks that a wait may sleep now (0: something changed, look again);
   the program counts as asleep until __mac_dozed. Main thread. */
long __mac_doze(void);
void __mac_dozed(void);
/* A wait whose end nobody announces (a time, the network): the main thread
   looks again at the next tick. */
void __mac_doze_not(void);
/* The same without an announcement: the ticks that such a wait of the main
   thread may sleep now, when the program has no other threads. At first 0,
   which lets the other programs run and comes back at once; the longer
   nothing happens, the longer. __mac_waited follows the sleep. A new wait
   begins with __mac_wait_over, and __mac_wait_till gives the tick (not 0) by
   which it must have looked again. */
long __mac_wait_ticks(void);
void __mac_waited(void);
void __mac_wait_over(void);
void __mac_wait_till(unsigned long tick);
int __mac_winched(void); /* a wait is to end with EINTR: the terminal has another size */
/* thread.c: a turn of a wait that __mac_changed ends. */
void __mac_wait_woken(void);
/* Something changed that other programs may wait for (any thread). */
void __mac_changed(void);
/* The wakes themselves (the main thread, or mp.c's waker). */
void __mac_wake_sleepers(void);
/* mp.c: has the waker make them. 0: not on a task, or it cannot. */
#if defined(__powerpc__)
int __mac_mp_wake_others(void);
#else
#define __mac_mp_wake_others() 0
#endif
#if defined(__powerpc__)
int __mac_mp_can_wake(void);
#else
#define __mac_mp_can_wake() 0
#endif

/* The table, made when make is set (the main thread) and there is none.
   NULL: there is none, or this System has no NewGestaltValue. */
struct sh_table *__mac_sh_table(int make);
int __mac_has_processes(void);

/* This program's entry when a parent started it, or NULL. */
extern struct sh_proc *__mac_me;
/* The low long of this program's serial number (getpid). */
extern unsigned long __mac_pid;

/* __crt_main: finds the parent's entry, and takes the arguments, the
   environment, the current folder and the descriptors. Gives 1 when there
   is one. */
int __mac_proc_attach(int *argc, char ***argv);
/* _exit: gives the shared descriptors back, and the status to the parent.
   Gives 1 when there is a parent. */
int __mac_proc_exit(int status);
void __mac_need_quickdraw(void);
/* Acts on a signal from another program (the main thread, at its waits). */
void __mac_proc_signals(void);
/* Runs main in an MP task when the program asks for that
   (__mac_main_task_stack). Comes back only if it does not. */
void __mac_proc_run_main(int argc, char **argv);
int __mac_on_main_task(void);   /* whether this is the task that runs main, when one does */

/* The main thread's wait for another program: sleeps for a tick, so that
   the other programs and the MP tasks have the processor. Gives 1 when the
   user interrupted (Command-period in the console window). */
int __mac_idle(void);
/* The events that the main thread's waits take: Apple events (highLevelEventMask) in a program without an
   event loop of its own (a tool: it is in the background only, or another
   program started it and it has no windows), else 0. The Finder shuts the
   Mac down only when every program has answered its quit event by ending. */
short __mac_wait_events(void);
/* Acts on an event that a wait took. */
void __mac_wait_event(EventRecord *ev);
/* The user, or the Finder at shutdown, quits the program: as SIGTERM. */
void __mac_quit_asked(void);
/* What the library does inside the program's own event calls (mp.c). */
void __mac_proc_hook(void);
/* What a parent does at its waits (spawn.c): shows the children's output
   and reads the lines they ask for. */
extern void (*__mac_children)(void);
/* The user interrupted: SIGINT for the children (spawn.c). */
extern void (*__mac_children_stop)(void);
/* This program ends (spawn.c). */
extern void (*__mac_children_end)(void);
/* What the unrouted posix_spawn and posix_spawnp give when they have done a
   part of the work and are to be called again (route.c does). No errno. */
enum { SPAWN_MORE = -1 };

/* The console window's part of __mac_idle, when there is a window: waits at
   most a tick for an event and handles it. want: a child waits for a line,
   so what is typed is shown and edited (it is kept for later otherwise).
   Gives CON_... bits. */
enum { CON_STOP = 1, CON_LINE = 2 };
extern int (*__mac_console_idle)(int want);
/* fd.c: the console, whatever descriptors 0 to 2 are now. */
long __mac_con_in(void *buf, size_t n);
long __mac_con_out(const void *buf, size_t n);
/* 1: a child waits for a line; 2: the window has it */
extern volatile int __mac_con_want;

/* Around every use of a lock in the shared table: a program that ends waits
   until its tasks are out of them, and a task that comes later stops. */
void __mac_sh_enter(void);
void __mac_sh_leave(void);

/* mp.c */
#if defined(__powerpc__)
int __mac_mp_serving(void);     /* the main thread runs a task's request now */
#else
#define __mac_mp_serving() 0
#endif
void __mac_breathe(void);
int __mac_canceled(void);       /* 1, with errno, after mac_cancel_io(1) */
void __mac_sigpipe(void);       /* raise(SIGPIPE); a parent sees which signal it was */
int __mac_on_main(void);        /* on the main thread's own stack */
#if defined(__powerpc__)
void __mac_mp_nap(int ms);      /* a task sleeps */
#else
#define __mac_mp_nap(ms) ((void)(ms))
#endif

/* fd.c. export describes descriptor fd for a child, and counts one more
   reference: 0, or an errno. import makes a description for obj in the
   child and gives it to the count descriptors listed. */
int __mac_fd_export(int fd, struct sh_obj *out);
/* The same for one end of a socketpair: what the child reads goes to *in and
   what it writes to *out, both ends of pipes; either may be NULL (with both it
   only asks). ENOTSUP when fd is no such socket. */
int __mac_fd_export_pair(int fd, struct sh_obj *in, struct sh_obj *out);
/* What does it (sockpair.c), once the program has made such a pair. */
extern int (*__mac_pair_export)(void *sock, struct sh_obj *in, struct sh_obj *out);
/* At the end of the program: gives back the pipes of a socket. */
extern void (*__mac_pair_exit)(void *sock);
/* As its descriptor 0, 1 or 2 a child has one direction of such a socket, a
   pipe. A higher one, SH_SOCKET_FD of the flags, is a socket again: two entries
   in objs, first the one to read, that no element of fds names. A program with
   an earlier library gives them back at its start. */
#define SH_SOCKET 0x40000000
#define SH_SOCKET_FLAGS(fd, nonblock) (SH_SOCKET | (fd) << 1 | (nonblock))
#define SH_SOCKET_FD(flags) (((flags) & ~SH_SOCKET) >> 1)
/* Makes that descriptor in the child (socket.c, if the program has sockets). */
int __mac_pair_import(const struct sh_obj *in, const struct sh_obj *out) __attribute__((weak));
int __mac_fd_import(const struct sh_obj *obj, const int *fds, int count);
int __mac_fd_cloexec(int fd);   /* -1: not open; else the flag */
int __mac_fd_same(int a, int b);
void __mac_fd_close_all(void);
/* Takes back a reference (of an export, or of a child that has ended). */
void __mac_sh_release(struct sh_obj *obj);
/* The child gave its reference to p back itself. */
void __mac_sh_unheld(void *p, int kind);

/* filelock.c: the locks of files, in a table that programs share. */
#if defined(__m68k__)
#pragma pack(push, 2)          /* it is in the shared table of locks */
#endif
struct __mac_file_id {
  short vref;                   /* the volume */
  long num;                     /* the file's number there */
};
#if defined(__m68k__)
#pragma pack(pop)
#endif
struct __mac_lock_info {
  unsigned long pid;            /* 0: nobody's lock is in the way */
  int excl;
  long start, end;
};
/* Sets the lock of a range (kind 1 to share, 2 alone, 0: takes it away) for
   owner, an open file (shared: a struct sh_file), or NULL: for this program.
   Gives 0, EAGAIN when another one's lock is in the way, or ENOLCK. With who
   it only asks. Any thread; never waits. */
int __mac_lock(const struct __mac_file_id *f, void *owner, int shared, int kind, long start, long end,
               struct __mac_lock_info *who);
void __mac_lock_drop(void *owner);                      /* the open file is closed */
void __mac_lock_closed(const struct __mac_file_id *f);  /* this program closed a descriptor of f */
void __mac_lock_moved(void *from, struct sh_file *to);  /* the open file is shared now */
void __mac_lock_exit(void);
extern int __mac_locks_used;    /* this program has made a lock */
OSErr __mac_gestalt_new(OSType selector, long value);

/* spawn.c: whether the application with this Mac path runs now. */
int __mac_runs(const unsigned char *name);
/* Has this program the file open, and gave it to no other one (fd.c)? */
int __mac_fd_only_here(const struct __mac_file_id *f);
/* files.c: files deleted while they were open, which go when they are closed. */
extern volatile long __mac_away;
void __mac_away_delete(void);

/* pipe.c */
extern const struct __mac_fd_ops __mac_pipe_ops;
struct sh_pipe *__mac_sh_new_pipe(void);
long __mac_ring_read(struct sh_pipe *p, void *buf, size_t n);  /* never waits */
long __mac_ring_write(struct sh_pipe *p, const void *buf, size_t n);
void __mac_ring_pause(int *turns);
int __mac_pipe_export(void *obj, struct sh_obj *out);
void *__mac_pipe_import(const struct sh_obj *obj);

/* proc.c: a child's console */
extern const struct __mac_fd_ops __mac_rcon_ops;
/* fork.c. The number of the child that this program is now, or 0; what it
   does at _exit (flush 0) and at exit; waitpid's first look. */
extern pid_t __mac_fork_pid;
extern void (*__mac_fork_exit)(int status, int flush);
extern pid_t (*__mac_fork_wait)(pid_t pid, int *status);
/* spawn.c: a child of fork has ended without exec (SIGCHLD follows). */
void __mac_fork_end(void);
extern volatile int __mac_fork_ended;
void *__mac_fds_save(void);
void __mac_fds_restore(void *copy);
/* The open objects with these ops for which is(object, arg) is true. */
int __mac_fd_count(const struct __mac_fd_ops *ops, int (*is)(void *obj, void *arg), void *arg);

void __mac_folder_now(short *vref, long *dir); /* path.c */

#endif
