/* Checks posix_spawn, waitpid, kill and pipes between programs. PowerPC,
 * Mac OS 8.6 or later: run it on a Mac or in an emulator that runs Mac OS
 * (tools/simppc.py starts no programs; tests/run.sh links this only). The
 * lines are in "spawn Output", next to the program; "all ok" is the last.
 *
 * The children are this program too, started with an argument. They come
 * from copies of its file, since Mac OS runs an application file once.
 *
 *   python3 tools/macapp.py --cpu ppc --background-only -o spawn.bin -- tests/spawn.c
 *   (with --main-task: the same, with each main in a preemptive task)
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <macspawn.h>

extern char **environ;

/* ---- the children ---- */

static int child(int argc, char **argv) {
  char buf[300];
  const char *what = argv[1];
  if (!strcmp(what, "args")) {
    const char *v = getenv("SPAWN_TEST");
    printf("%d", argc);
    for (int i = 2; i < argc; i++)
      printf(" [%s]", argv[i]);
    printf(" %s\n", v ? v : "-");
    return 7;
  }
  if (!strcmp(what, "count")) {
    for (int i = 1, n = atoi(argv[2]); i <= n; i++)
      printf("%d\n", i);
    return 0;
  }
  if (!strcmp(what, "copy")) {
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0)
      fwrite(buf, 1, n, stdout);
    return 0;
  }
  if (!strcmp(what, "sum")) {
    long lines = 0, sum = 0;
    while (fgets(buf, sizeof buf, stdin)) {
      sum += atol(buf);
      lines++;
    }
    printf("%ld %ld\n", lines, sum);
    return 0;
  }
  if (!strcmp(what, "forever")) { /* until its reader is gone, or a signal */
    while (puts("y") >= 0)
      ;
    return 1;
  }
  if (!strcmp(what, "sleep")) {
    sleep(60);
    return 0;
  }
  if (!strcmp(what, "both")) {
    printf("out\n");
    fflush(stdout);
    fprintf(stderr, "err\n");
    return 0;
  }
  if (!strcmp(what, "abort"))
    abort();
  return 99;
}

/* ---- the parent ---- */

static const char *self;
static int failed;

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

/* Starts "self what arg" with in, out and err as its descriptors 0 to 2
   (-1: this program's own). The others are O_CLOEXEC here. */
static pid_t start(int in, int out, int err, const char *what, const char *arg) {
  posix_spawn_file_actions_t acts;
  char *argv[] = {"spawn", (char *)what, (char *)arg, NULL};
  pid_t pid;
  int e;
  posix_spawn_file_actions_init(&acts);
  if (in >= 0)
    posix_spawn_file_actions_adddup2(&acts, in, 0);
  if (out >= 0)
    posix_spawn_file_actions_adddup2(&acts, out, 1);
  if (err >= 0)
    posix_spawn_file_actions_adddup2(&acts, err, 2);
  e = posix_spawn(&pid, self, &acts, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&acts);
  if (e) {
    errno = e;
    return -1;
  }
  return pid;
}

static int status_of(pid_t pid) {
  int s = -1;
  return pid > 0 && waitpid(pid, &s, 0) == pid ? s : -1;
}

/* All that comes from fd, as a string; closes fd. */
static char *all(int fd) {
  static char text[2000];
  size_t n = 0;
  ssize_t k;
  while (n < sizeof text - 1 && (k = read(fd, text + n, sizeof text - 1 - n)) > 0)
    n += (size_t)k;
  text[n] = 0;
  close(fd);
  return text;
}

static void *in_a_thread(void *result) {
  *(int *)result = status_of(start(-1, open("/dev/null", O_WRONLY | O_CLOEXEC), -1, "args", NULL));
  return NULL;
}

static void parent(void) {
  int p[2], q[2], s, fd;
  pid_t a, b, c;
  pthread_t th;
  char *t;

  setenv("SPAWN_TEST", "a value", 1);
  pipe2(p, O_CLOEXEC);
  a = start(-1, p[1], -1, "args", "two words");
  close(p[1]);
  t = all(p[0]);
  s = status_of(a);
  check("arguments, environment, status",
        WIFEXITED(s) && WEXITSTATUS(s) == 7 && !strcmp(t, "3 [two words] a value\n"));

  pipe2(p, O_CLOEXEC);
  a = start(-1, p[1], p[1], "both", NULL);
  close(p[1]);
  t = all(p[0]);
  check("2>&1", status_of(a) == 0 && !strcmp(t, "out\nerr\n"));

  fd = open("spawn.tmp", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  write(fd, "head\n", 5);
  s = status_of(start(-1, fd, -1, "count", "2"));
  write(fd, "tail\n", 5);
  lseek(fd, 0, SEEK_SET);
  check("one position for a file", s == 0 && !strcmp(all(fd), "head\n1\n2\ntail\n"));
  unlink("spawn.tmp");

  /* more than the pipes hold, so the three run at the same time */
  pipe2(p, O_CLOEXEC);
  pipe2(q, O_CLOEXEC);
  a = start(-1, p[1], -1, "count", "20000");
  b = start(p[0], q[1], -1, "copy", NULL);
  close(p[0]);
  close(p[1]);
  close(q[1]);
  pipe2(p, O_CLOEXEC);
  c = start(q[0], p[1], -1, "sum", NULL);
  close(q[0]);
  close(p[1]);
  t = all(p[0]);
  check("count | copy | sum", status_of(a) == 0 && status_of(b) == 0 && status_of(c) == 0 &&
                                  !strcmp(t, "20000 200010000\n"));

  pipe2(p, O_CLOEXEC);
  a = start(-1, p[1], -1, "forever", NULL);
  close(p[1]);
  read(p[0], q, 2);
  close(p[0]);
  s = status_of(a);
  check("a pipe without a reader", WIFSIGNALED(s) && WTERMSIG(s) == SIGPIPE);

  fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
  a = start(-1, fd, -1, "forever", NULL);
  close(fd);
  check("it runs", mac_spawn_kind(a, 10000) == MAC_SPAWN_TOOL && waitpid(a, &s, WNOHANG) == 0 &&
                       kill(a, 0) == 0);
  kill(a, SIGTERM);
  s = status_of(a);
  check("SIGTERM to a busy program", WIFSIGNALED(s) && WTERMSIG(s) == SIGTERM);
  a = start(-1, -1, -1, "sleep", NULL);
  mac_spawn_kind(a, 10000);
  kill(a, SIGINT);
  s = status_of(a);
  check("SIGINT to a sleeping program", WIFSIGNALED(s) && WTERMSIG(s) == SIGINT);
  s = status_of(start(-1, -1, -1, "abort", NULL));
  check("abort", s > 0);

  s = -1;
  if (pthread_create(&th, NULL, in_a_thread, &s) == 0)
    pthread_join(th, NULL);
  check("from a thread", WIFEXITED(s) && WEXITSTATUS(s) == 7);

  self = "no such program";
  check("ENOENT", start(-1, -1, -1, "args", NULL) < 0 && errno == ENOENT);
  check("ECHILD", waitpid(-1, &s, 0) < 0 && errno == ECHILD);
}

int main(int argc, char **argv) {
  if (argc > 1)
    return child(argc, argv);
  self = argv[0];
  parent();
  printf(failed ? "FAILED\n" : "all ok\n");
  return failed;
}
