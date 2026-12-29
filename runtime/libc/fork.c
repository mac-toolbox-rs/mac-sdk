/* fork, vfork, execve: a limited fork (PowerPC, where posix_spawn is).
 *
 * All programs have one address space, so a child cannot have a copy of this
 * program's memory at the same addresses. As with vfork elsewhere, the child
 * is this thread itself: fork gives 0, and the code that follows runs as the
 * child, until it calls execve (or another exec function), _exit or exit.
 * Then this thread goes back to the call of fork, which gives the child's
 * process number. What that takes is kept at the fork and put back:
 *
 *   - the registers, and the thread's whole stack from the caller of fork up
 *     (so, unlike with vfork, the function that called it may return);
 *   - the descriptors: the child has a copy of the table, as it should;
 *   - the current folder, the signal handlers and the environment.
 *
 * What the child changes in the program's variables and in the heap stays
 * changed. And the parent waits: the two never run at the same time, so a
 * child that does not call exec cannot serve its parent (a daemon, or the
 * writer of a pipe that the parent reads: up to 64 KB fit into the pipe, then
 * the write fails with EDEADLK, instead of a wait for ever).
 *
 * With other threads fork fails with EAGAIN: the descriptors are theirs too.
 * getpid gives the child a number of its own, which is also what waitpid
 * takes for a child that ended without exec; one that called exec has the
 * number of the program that it became. A fork in a child is possible.
 * The AltiVec registers are not kept.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <alloca.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <Files.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

/* route.h renames these to the unrouted ones in this file. The caller of
   execve may be a task: it needs the ones that the main thread runs (route.c). */
#undef posix_spawn
#undef waitpid
#undef close
int posix_spawn(pid_t *restrict pid, const char *restrict path, const posix_spawn_file_actions_t *a,
                const posix_spawnattr_t *restrict attr, char *const argv[restrict],
                char *const envp[restrict]);
pid_t waitpid(pid_t pid, int *status, int options);
int close(int fd);

extern char **environ;

/* An address in this function's frame, or below it. */
#if defined(__m68k__)            /* the M68k backend has no __builtin_frame_address */
static __inline__ __attribute__((always_inline)) char *HERE(void) {
  char *sp;
  __asm__ volatile("move.l %%sp,%0" : "=r"(sp));
  return sp;
}
#else
#define HERE() ((char *)__builtin_frame_address(0))
#endif

#define SIGNALS 32
#define FIRST_PID 0x40000000L   /* no process of Mac OS has such a number */

struct child {
  struct child *outer;          /* the child that this one was made in, or NULL */
  jmp_buf at;
  char *sp;                     /* the stack from fork's frame up, and its copy */
  char *stack;
  size_t len;
  pid_t pid, was_pid;
  void *fds;
  short vref;
  long dir;
  int at_root;
  void (*handler[SIGNALS])(int);
  char **env, *env_text;        /* a copy of the environment: the list and the strings */
};

/* A copy of the environment. setenv may change the strings in their places. */
static int copy_env(struct child *c) {
  size_t n = 0, size = 0, i;
  char *s;
  while (environ && environ[n])
    size += strlen(environ[n++]) + 1;
  c->env = malloc((n + 1) * sizeof *c->env);
  s = c->env_text = malloc(size + 1);
  if (!c->env || !s)
    return 0;
  for (i = 0; i < n; i++) {
    c->env[i] = strcpy(s, environ[i]);
    s += strlen(s) + 1;
  }
  c->env[n] = NULL;
  return 1;
}

/* Takes the copy when the child changed the environment. */
static void put_env(struct child *c) {
  size_t i = 0;
  while (environ && environ[i] && c->env[i] && strcmp(environ[i], c->env[i]) == 0)
    i++;
  if ((environ && environ[i]) || c->env[i]) {
    environ = c->env;
    c->env = NULL;
    c->env_text = NULL;
  }
}

static struct child *now;       /* the child that runs, or NULL */
static pid_t result;            /* what fork gives in the parent */

/* The children that ended without exec and that nobody waited for yet. */
static struct { pid_t pid; int status; } ended[16];

static pid_t wait_ended(pid_t pid, int *status) {
  size_t i;
  for (i = 0; i < sizeof ended / sizeof *ended; i++)
    if (ended[i].pid && (pid <= 0 || ended[i].pid == pid)) {
      pid = ended[i].pid;
      if (status)
        *status = ended[i].status;
      ended[i].pid = 0;
      return pid;
    }
  return 0;
}

/* The end of the stack that sp is in: the main thread's and a task's are
   known; another thread's is where the chain of its frames ends. */
static char *stack_end(char *sp) {
  const struct __mac_stack *s = __mac_mp_on_task() ? NULL : __mac_stack_current;
  char *lo, *hi;
  if (__mac_mp_task_stack(&lo, &hi) && hi)
    return hi;
  if (s && s->lo && sp >= s->lo && sp < s->hi)
    return s->hi;
#if defined(__m68k__)
  return *(char **)0x908;       /* CurStackBase; pthreads are not here, fork refuses them */
#else
  while (*(char **)sp > sp && *(char **)sp - sp < 0x400000)
    sp = *(char **)sp;
  return sp;
#endif
}

static __attribute__((noinline, noreturn)) void put_stack(struct child *c) {
  memcpy(c->sp, c->stack, c->len);
  longjmp(c->at, 1);
}

/* Goes back to fork, from below what put_stack overwrites. */
static __attribute__((noinline, noreturn)) void back(struct child *c) {
  char *here = HERE();
  if (here > c->sp - 1024) {
    volatile char *room = alloca((size_t)(here - c->sp) + 1024);
    room[0] = 0;
    put_stack(c);
  }
  put_stack(c);
}

/* The File Manager's part, on the main thread. */
static void on_main(void (*f)(void *), void *arg) {
  if (__mac_mp_on_task())
    __mac_blue_call(f, arg);
  else
    f(arg);
}

static void keep_folder(void *arg) {
  struct child *c = arg;
  __mac_folder_now(&c->vref, &c->dir);
  c->at_root = __mac_at_root;
}

static void put_files(void *arg) {
  struct child *c = arg;
  WDPBRec wd;
  short vref;
  long dir;
  __mac_fds_restore(c->fds);
  __mac_folder_now(&vref, &dir);
  if (vref != c->vref || dir != c->dir) {
    memset(&wd, 0, sizeof wd);
    wd.ioVRefNum = c->vref;
    wd.ioWDDirID = c->dir;
    if (PBHSetVolSync(&wd) == noErr)
      __mac_cwd_set(c->vref, c->dir);
  }
  __mac_at_root = c->at_root;
}

/* The child is over: puts back what was, and gives pid to the parent. */
static __attribute__((noreturn)) void leave(pid_t pid) {
  struct child *c = now;
  int i;
  on_main(put_files, c);
  for (i = 1; i < SIGNALS; i++)
    signal(i, c->handler[i]);
  put_env(c);
  now = c->outer;
  __mac_fork_pid = c->was_pid;
  if (!now)
    __mac_fork_exit = NULL;
  result = pid;
  back(c);
}

/* _exit and exit, in a child: they come back when the caller is not it. */
static void child_exit(int status, int flush) {
  char *sp = HERE();
  size_t i = 0;
  pid_t pid = now->pid;
  if (sp < now->sp - 0x100000 || sp >= now->sp + now->len)
    return;
  if (flush)
    fflush(NULL);
  while (i < sizeof ended / sizeof *ended - 1 && ended[i].pid)
    i++;
  ended[i].pid = pid;
  ended[i].status = (status & 0xFF) << 8;
  __mac_fork_end();
  leave(pid);
}

static void free_child(struct child *c) {
  free(c->stack);
  free(c->env);
  free(c->env_text);
  free(c);
}

__attribute__((noinline)) pid_t fork(void) {
  static pid_t last = FIRST_PID;
  struct child *c;
  int i, was = errno;
  /* A thread that was joined just now may still count. */
  for (i = 0; __mac_threads_running() > (__mac_mp_on_task() ? 1 : 0); i++) {
    if (i == 30) {
      errno = EAGAIN;
      return -1;
    }
    usleep(1000);
  }
  c = calloc(1, sizeof *c);
  if (!c)
    goto no_memory;
  c->sp = HERE();
  c->len = (size_t)(stack_end(c->sp) - c->sp);
  c->stack = malloc(c->len);
  if (!c->stack || !copy_env(c) || !(c->fds = __mac_fds_save())) {
    free_child(c);
    goto no_memory;
  }
  if (setjmp(c->at) != 0) {     /* the parent again */
    free_child(c);
    errno = was;
    return result;
  }
  memcpy(c->stack, c->sp, c->len);
  on_main(keep_folder, c);
  for (i = 1; i < SIGNALS; i++) {
    c->handler[i] = signal(i, SIG_DFL);
    if (c->handler[i] != SIG_ERR)
      signal(i, c->handler[i]);
  }
  c->was_pid = __mac_fork_pid;
  __mac_fork_pid = c->pid = ++last;
  c->outer = now;
  now = c;
  __mac_fork_wait = wait_ended;
  __mac_fork_exit = child_exit;
  return 0;

no_memory:
  errno = ENOMEM;
  return -1;
}

pid_t vfork(void) {
  return fork();
}

/* Runs path in place of this program. After a fork the program is the child.
   Else the program starts, and this one waits for it and ends with its
   status. */
int execve(const char *path, char *const argv[], char *const envp[]) {
  static char *empty[1];
  pid_t pid;
  int st, fd, e = posix_spawn(&pid, path, NULL, NULL, argv, envp ? envp : empty);
  if (e) {
    errno = e;
    return -1;
  }
  if (now)
    leave(pid);
  for (fd = 0; fd < MAC_NFD; fd++)
    if (__mac_fd_cloexec(fd) >= 0)
      close(fd);
  waitpid(pid, &st, 0);
  _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}
