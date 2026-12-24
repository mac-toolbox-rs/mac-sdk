/* Checks the limited fork (runtime/libc/fork.c). PowerPC. In the simulator
 * (tests/run.sh) everything but exec; on a Mac or in an emulator with Mac OS
 * 8.6 or later also exec, of this program itself: start it as spawn.c.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed, at_exit_runs;
static void check(const char *what, int ok) {
  int e = errno;
  printf("%s: %s", what, ok ? "ok" : "FAILED");
  if (!ok) {
    failed = 1;
    printf(" (errno %d)", e);
  }
  printf("\n");
  fflush(stdout);
}
static void count_exit(void) { at_exit_runs++; }
static void on_term(int sig) { (void)sig; }

/* The caller of fork returns in the child, and its frame is used again. */
static __attribute__((noinline)) pid_t fork_below(int *local) {
  volatile int mine[64];
  pid_t pid;
  for (int i = 0; i < 64; i++)
    mine[i] = i * 3;
  pid = fork();
  if (pid > 0)
    for (int i = 0; i < 64; i++)
      *local += mine[i] != i * 3;
  return pid;
}
static __attribute__((noinline)) int spoil(int depth) {
  volatile char room[600];
  memset((char *)room, 0x5A, sizeof room);
  return depth ? spoil(depth - 1) + room[depth] : room[0];
}

static int status_of(pid_t pid) {
  int s = -1;
  return pid > 0 && waitpid(pid, &s, 0) == pid ? s : -1;
}

static void *a_thread(void *arg) {
  char c;
  read(*(int *)arg, &c, 1);
  return NULL;
}

/* Runs argv as a shell does, with its output in a pipe. */
static int run(const char *path, char **argv, char *out, size_t room, pid_t *was) {
  int p[2], s;
  ssize_t n, k = 0;
  pid_t pid;
  pipe(p);
  pid = fork();
  if (pid == 0) {
    dup2(p[1], 1);
    close(p[0]);
    close(p[1]);
    setenv("FORK_TEST", "from the child", 1);
    execvp(path, argv);
    _exit(127);
  }
  close(p[1]);
  while (k < (ssize_t)room - 1 && (n = read(p[0], out + k, room - 1 - (size_t)k)) > 0)
    k += n;
  out[k] = 0;
  close(p[0]);
  s = status_of(pid);
  *was = pid;
  return s;
}

int main(int argc, char **argv) {
  int p[2], n, s, local = 0, me = (int)getpid();
  volatile int kept = 5;
  char text[200], here[300], there[300];
  static char much[70000];
  pid_t pid, inner;
  pthread_t th;
  struct stat st;

  if (argc > 1 && !strcmp(argv[1], "child")) {
    const char *v = getenv("FORK_TEST");
    printf("%d [%s] %s\n", argc, argv[2], v ? v : "-");
    return 9;
  }
  atexit(count_exit);
  setenv("FORK_ENV", "parent", 1);
  mkdir("fork.dir", 0755);
  getcwd(here, sizeof here);
  signal(SIGTERM, on_term);
  pipe(p);

  pid = fork();
  if (pid == 0) {
    kept = 6;
    dup2(p[1], 1);
    close(p[0]);
    close(p[1]);
    chdir("fork.dir");
    signal(SIGTERM, SIG_IGN);
    setenv("FORK_ENV", "x", 1);
    setenv("FORK_MORE", "more", 1);
    n = sprintf(text, "%d %d", kept, getpid() != me);
    write(1, text, (size_t)n);
    _exit(3);
  }
  check("fork", pid > 0 && pid != me && getpid() == me);
  check("the parent's variables", kept == 5 && local == 0);
  close(p[1]);
  n = (int)read(p[0], text, sizeof text);
  check("what the child wrote", n == 3 && !memcmp(text, "6 1", 3));
  check("the end of the pipe", read(p[0], text, 1) == 0);
  close(p[0]);
  s = -1;
  check("waitpid", waitpid(pid, &s, 0) == pid && WIFEXITED(s) && WEXITSTATUS(s) == 3);
  check("once", waitpid(pid, &s, 0) < 0 && errno == ECHILD);
  getcwd(there, sizeof there);
  check("the current folder", !strcmp(here, there));
  check("the signals", signal(SIGTERM, SIG_DFL) == on_term);
  check("the environment", !strcmp(getenv("FORK_ENV"), "parent") && !getenv("FORK_MORE"));

  pid = fork_below(&local);
  if (pid == 0) {
    spoil(12);
    exit(4);
  }
  s = status_of(pid);
  check("a caller that returned", local == 0 && WEXITSTATUS(s) == 4);
  check("exit runs no atexit function", at_exit_runs == 0);

  pid = fork();
  if (pid == 0) {
    inner = fork();
    if (inner == 0)
      _exit(5);
    s = status_of(inner);
    _exit(inner != getpid() ? WEXITSTATUS(s) + 1 : 0);
  }
  check("a child's child", WEXITSTATUS(status_of(pid)) == 6);

  pipe(p);
  pid = fork();
  if (pid == 0) {
    memset(much, 'a', sizeof much);
    n = (int)write(p[1], much, sizeof much);
    s = (int)write(p[1], much, 1);
    _exit(n > 0 && n < (int)sizeof much && s < 0 && errno == EDEADLK ? 0 : 1);
  }
  check("a full pipe", status_of(pid) == 0);
  close(p[0]);
  close(p[1]);

  pipe(p);
  if (pthread_create(&th, NULL, a_thread, &p[0]) == 0) {
    pid = fork();
    if (pid == 0)
      _exit(0);
    check("not with threads", pid < 0 && errno == EAGAIN);
    write(p[1], "x", 1);
    pthread_join(th, NULL);
  }
  close(p[0]);
  close(p[1]);

  pid = fork();
  if (pid == 0) {
    execl("/no such/program", "program", (char *)0);
    _exit(127);
  }
  check("exec of nothing", WEXITSTATUS(status_of(pid)) == 127);

#ifndef SIMULATED
  {
    char *args[] = {argv[0], "child", "two words", NULL}, out[200];
    s = run(argv[0], args, out, sizeof out, &pid);
    check("exec", WIFEXITED(s) && WEXITSTATUS(s) == 9 && !strcmp(out, "3 [two words] from the child\n"));
    check("its number", pid > 0 && pid < 0x40000000);
    check("not the parent's environment", !getenv("FORK_TEST"));
    for (n = 0, s = 9 << 8; n < 20 && WEXITSTATUS(s) == 9; n++)
      s = run(argv[0], args, out, sizeof out, &pid);
    check("twenty times", n == 20);
    pid = vfork();
    if (pid == 0) {
      execvp(argv[0], args);
      _exit(127);
    }
    check("vfork", WEXITSTATUS(status_of(pid)) == 9);
  }
#else
  (void)run;
  (void)argv;
#endif
  rmdir("fork.dir");
  check("no descriptor was lost", (n = open("/dev/null", O_RDONLY)) == 3 && fstat(n, &st) == 0);
  printf(failed ? "some FAILED\n" : "all ok\n");
  return failed;
}
