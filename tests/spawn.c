/* Checks posix_spawn, waitpid, kill and pipes between programs. PowerPC with
 * Mac OS 8.6 or later, or 68k with System 7 or later: run it on a Mac or in
 * an emulator that runs Mac OS
 * (tools/simppc.py starts no programs; tests/run.sh links this only). The
 * lines are in "spawn Output", next to the program; "all ok" is the last.
 *
 * The children are this program too, started with an argument. They come
 * from copies of its file, since Mac OS runs an application file once.
 *
 *   python3 tools/macapp.py --cpu ppc --background-only -o spawn.bin -- tests/spawn.c
 *   (with --main-task: the same, with each main in a preemptive task)
 *   python3 tools/macapp.py --cpu ppc --background-only --no-libc -o spawn-dies.bin -- tests/spawn-dies.c
 *   (optional, next to it: a tool that ends before the library starts)
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <AppleEvents.h>
#include <Processes.h>
#include <unistd.h>
#include <macspawn.h>
#include <macstack.h>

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
  if (!strcmp(what, "slow")) { /* as a compiler: errors now, the rest later */
    fprintf(stderr, "first\n");
    sleep(2);
    for (int i = 0; i < 3000; i++)
      printf("line %d\n", i);
    for (int i = 0; i < 3000; i++)
      fprintf(stderr, "warning %d\n", i);
    return 3;
  }
  if (!strcmp(what, "parent")) {
    printf("%ld\n", (long)getppid());
    return 0;
  }
  if (!strcmp(what, "lock")) { /* holds both kinds until its input ends */
    int fd = open("lock.tmp", O_RDWR | O_CLOEXEC);
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 10, .l_len = 10};
    printf("%d %d\n", flock(fd, LOCK_EX | LOCK_NB), fcntl(fd, F_SETLK, &l));
    fflush(stdout);
    read(0, buf, 1);
    if (argv[2])
      ExitToShell(); /* a crash: the library's exit does not run */
    return 0;
  }
  if (!strcmp(what, "close")) { /* as git: its own fclose, then the flush at exit */
    void *p[64];
    printf("closed\n");
    if (fclose(stdout) != 0)
      return 1;
    for (int i = 0; i < 64; i++)
      if ((p[i] = malloc((size_t)(i % 16 + 1) * 4)))
        memset(p[i], 0x5a, (size_t)(i % 16 + 1) * 4);
    return 0;
  }
  if (!strcmp(what, "holds")) { /* exit with a FILE locked */
    printf("held\n");
    flockfile(stdout);
    exit(0);
  }
  if (!strcmp(what, "socket")) { /* gives back what comes on descriptor 5, until its end */
    long n;
    struct sockaddr_storage a;
    socklen_t len = sizeof a;
    if (getsockname(5, (struct sockaddr *)&a, &len) < 0 || a.ss_family != AF_UNIX)
      return 1;
    while ((n = read(5, buf, sizeof buf)) > 0)
      if (send(5, buf, (size_t)n, 0) != n)
        return 2;
    return n == 0 ? 6 : 3;
  }
  if (!strcmp(what, "abort"))
    abort();
  return 99;
}

/* ---- the parent ---- */

static const char *self;
static int failed;

/* As the Finder does at shutdown. */
static int ask_to_quit(pid_t pid) {
  ProcessSerialNumber psn = {0, (unsigned long)pid};
  AEDesc to;
  AppleEvent ev, reply;
  AECreateDesc(typeProcessSerialNumber, &psn, sizeof psn, &to);
  AECreateAppleEvent(kCoreEventClass, kAEQuitApplication, &to, kAutoGenerateReturnID, kAnyTransactionID, &ev);
  return AESend(&ev, &reply, kAENoReply, kAENormalPriority, 0, NULL, NULL);
}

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

/* Reads a child's output and errors together, as Rust's Command::output and
   cargo do: poll on two pipes that do not block. */
static void *two_pipes(void *result) {
  int o[2], e[2], s, polls = 0;
  size_t n[2] = {0, 0};
  char buf[512];
  struct pollfd f[2];
  time_t began = time(NULL), first = 0;
  pid_t pid;
  pipe2(o, O_CLOEXEC);
  pipe2(e, O_CLOEXEC);
  pid = start(-1, o[1], e[1], "slow", NULL);
  close(o[1]);
  close(e[1]);
  f[0].fd = o[0];
  f[1].fd = e[0];
  for (int i = 0; i < 2; i++) {
    f[i].events = POLLIN;
    fcntl(f[i].fd, F_SETFL, O_NONBLOCK);
  }
  while ((f[0].fd >= 0 || f[1].fd >= 0) && poll(f, 2, -1) > 0) {
    polls++;
    for (int i = 0; i < 2; i++)
      if (f[i].fd >= 0 && f[i].revents) {
        ssize_t k = read(f[i].fd, buf, sizeof buf);
        if (k > 0) {
          n[i] += (size_t)k;
          if (i == 1 && !first)
            first = time(NULL);
        } else if (k == 0 || errno != EAGAIN) {
          f[i].fd = -1;
        }
      }
  }
  close(o[0]);
  close(e[0]);
  s = status_of(pid);
  /* 10 lines of 7 bytes, 90 of 8, 900 of 9, 2000 of 10; warnings: 3 more */
  *(int *)result = WIFEXITED(s) && WEXITSTATUS(s) == 3 && n[0] == 28890 && n[1] == 6 + 28890 + 9000 &&
                   first && time(NULL) - first >= 1 && polls > 2;
  if (!*(int *)result)
    printf("status %x, %lu and %lu bytes, %d polls, %ld s\n", s, (unsigned long)n[0],
           (unsigned long)n[1], polls, (long)(time(NULL) - began));
  return NULL;
}

static void *in_a_thread(void *result) {
  *(int *)result = status_of(start(-1, open("/dev/null", O_WRONLY | O_CLOEXEC), -1, "args", NULL));
  return NULL;
}

static int range(int fd, int cmd, int type, long start, long len) {
  struct flock l = {.l_type = (short)type, .l_whence = SEEK_SET, .l_start = start, .l_len = len};
  int r = fcntl(fd, cmd, &l);
  return cmd != F_GETLK ? r : l.l_type == F_UNLCK ? 0 : (int)(l.l_start * 100 + l.l_len);
}

/* Runs the script t.sh with the text line in front, and gives its output. */
static char *script(const char *line, const char *file, int *status) {
  int p[2], fd = open("t.sh", O_WRONLY | O_CREAT | O_TRUNC, 0755);
  char *argv[] = {"t", "one", "two words", NULL};
  posix_spawn_file_actions_t acts;
  pid_t pid;
  write(fd, line, strlen(line));
  close(fd);
  pipe2(p, O_CLOEXEC);
  posix_spawn_file_actions_init(&acts);
  posix_spawn_file_actions_adddup2(&acts, p[1], 1);
  *status = posix_spawnp(&pid, file, &acts, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&acts);
  close(p[1]);
  if (*status) {
    close(p[0]);
    return "";
  }
  *status = status_of(pid);
  return all(p[0]);
}

/* Scripts: what the first line names runs, with the script's path. */
static void scripts(void) {
  char line[400], dir[300], *path = getenv("PATH");
  int s;
  snprintf(line, sizeof line, "#! %s args\nrest\n", self);
  check("a script", !strcmp(script(line, "./t.sh", &s), "5 [./t.sh] [one] [two words] a value\n") &&
                        WEXITSTATUS(s) == 7);
  snprintf(line, sizeof line, "#!%s args \r", self);
  check("a script with the Mac's line ends", !strcmp(script(line, "./t.sh", &s), "5 [./t.sh] [one] [two words] a value\n") &&
                                                  WEXITSTATUS(s) == 7);
  strcpy(dir, self);
  *strrchr(dir, '/') = 0;
  setenv("PATH", dir, 1);
  snprintf(line, sizeof line, "#!/usr/bin/env %s\n", strrchr(self, '/') + 1);
  script(line, "./t.sh", &s);
  check("a script for env", WIFEXITED(s) && WEXITSTATUS(s) == 99); /* its first argument is ./t.sh: no such child */
  if (path)
    setenv("PATH", path, 1);
  else
    unsetenv("PATH");
  script("no script\n", "./t.sh", &s);
  check("text that is no script", s == ENOEXEC);
  script("#!./t.sh\n", "./t.sh", &s);
  check("a script for itself", s == ELOOP);
  script("#!/none/such\n", "./t.sh", &s);
  check("a script for nothing", s == ENOENT);
  unlink("t.sh");
  if (mkfifo("t.sh", 0755) == 0) {
    char *argv[] = {"t", NULL};
    pid_t pid;
    check("a named pipe is no script", posix_spawn(&pid, "./t.sh", NULL, NULL, argv, environ) == EACCES);
    unlink("t.sh");
  }
}

/* flock and fcntl's locks, in one program and between two. */
static void locks(void) {
  int p[2], q[2], a, b, mode;
  char t[20];
  a = open("lock.tmp", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  b = open("lock.tmp", O_RDWR | O_CLOEXEC);
  check("flock, shared", flock(a, LOCK_SH) == 0 && flock(b, LOCK_SH | LOCK_NB) == 0);
  check("flock, alone", flock(a, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK && flock(b, LOCK_UN) == 0 &&
                            flock(a, LOCK_EX | LOCK_NB) == 0 && flock(b, LOCK_SH | LOCK_NB) < 0);
  close(a);
  check("a close lets go", flock(b, LOCK_EX | LOCK_NB) == 0 && flock(b, LOCK_UN) == 0);
  a = open("lock.tmp", O_RDWR | O_CLOEXEC);
  for (mode = 0; mode < 2; mode++) {
    pid_t pid;
    pipe2(p, O_CLOEXEC);
    pipe2(q, O_CLOEXEC);
    pid = start(p[0], q[1], -1, "lock", mode ? "crash" : NULL);
    close(p[0]);
    close(q[1]);
    t[0] = 0;
    read(q[0], t, sizeof t);
    check("a child locks", !strncmp(t, "0 0\n", 4));
    check("its flock", flock(a, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK);
    check("its range", range(a, F_SETLK, F_RDLCK, 15, 1) < 0 && errno == EAGAIN &&
                           range(a, F_GETLK, F_WRLCK, 0, 0) == 1010 && range(a, F_SETLK, F_WRLCK, 0, 10) == 0 &&
                           range(a, F_SETLK, F_WRLCK, 20, 0) == 0);
    close(p[1]);
    check("a wait for it", flock(a, LOCK_EX) == 0 && range(a, F_SETLKW, F_WRLCK, 5, 10) == 0);
    status_of(pid);
    close(q[0]);
    close(b); /* fcntl's locks go with any descriptor of the file */
    check("a close of another descriptor", range(a, F_SETLK, F_UNLCK, 0, 0) == 0);
    b = open("lock.tmp", O_RDWR | O_CLOEXEC);
    flock(a, LOCK_UN);
  }
  check("a program that runs cannot be written to", open(self, O_WRONLY) < 0 && errno == ETXTBSY);
  check("but read", close(open(self, O_RDONLY)) == 0);
  check("unlink of an open file", unlink("lock.tmp") == 0 && access("lock.tmp", F_OK) < 0 && errno == ENOENT);
  t[0] = 0;
  check("which can be used", write(a, "text", 4) == 4 && pread(b, t, 4, 0) == 4 && !strncmp(t, "text", 4));
  close(a);
  close(b);
}

/* pthread_kill ends a read of an empty pipe, a sleep and a poll. */
static volatile int handled;
static int never[2];
static void on_usr1(int sig) { handled += sig == SIGUSR1; }
static void *until_a_signal(void *result) {
  struct timespec long_time = {60, 0};
  struct pollfd f = {never[0], POLLIN, 0};
  char c;
  int ok = read(never[0], &c, 1) < 0 && errno == EINTR;
  handled = 0;
  ok &= poll(&f, 1, -1) < 0 && errno == EINTR;
  handled = 0;
  nanosleep(&long_time, NULL);
  *(int *)result = ok;
  return NULL;
}
static void interrupts(void) {
  struct sigaction act;
  struct timespec bit = {0, 10000000};
  pthread_t th;
  time_t began = time(NULL);
  int ok = 0, done = 0, i;
  memset(&act, 0, sizeof act);
  act.sa_handler = on_usr1;
  sigaction(SIGUSR1, &act, NULL);
  pipe2(never, O_CLOEXEC);
  if (pthread_create(&th, NULL, until_a_signal, &ok))
    return;
  for (i = 0; i < 300 && !ok; i++) {
    pthread_kill(th, SIGUSR1);
    nanosleep(&bit, NULL);
    done = i;
  }
  pthread_join(th, NULL);
  check("pthread_kill", ok && done < 299 && time(NULL) - began < 20);
}

/* A stack whose size is not a multiple of 16 is aligned all the same. */
#if defined(__m68k__)
#define STACK_ALIGN 2
#else
#define STACK_ALIGN 16
#endif
static void *aligned(void *result) {
  _Alignas(STACK_ALIGN) volatile char a[16];
  size_t left = __mac_stack_free();
  a[0] = 0;
  *(int *)result = ((unsigned long)__builtin_frame_address(0) & (STACK_ALIGN - 1)) == 0 && left > 50000 && left < 70001;
  return NULL;
}

/* socketpair: an end as a child's standard descriptors, and as another one. */
static void sockets(void) {
  int s[2], o[2], st;
  char t[8000], *got;
  size_t n = 0;
  long k;
  pid_t a;
  struct pollfd pf;
  posix_spawn_file_actions_t acts;
  char *argv[] = {"spawn", "socket", NULL};

  socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s);
  socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, o);
  check("a socket has data already", write(s[0], "before ", 7) == 7);
  a = start(s[1], o[1], o[1], "copy", NULL);
  close(s[1]);
  close(o[1]);
  check("a child with sockets", a > 0);
  check("written to it", write(s[0], "after", 5) == 5 && close(s[0]) == 0);
  got = all(o[0]);
  check("what it gives back", !strcmp(got, "before after") && status_of(a) == 0);

  socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s);
  a = start(s[1], s[1], -1, "sum", NULL); /* one socket for both */
  close(s[1]);
  write(s[0], "20\n22\n", 6);
  check("one socket as 0 and 1", shutdown(s[0], SHUT_WR) == 0 && !strcmp(all(s[0]), "2 42\n") && status_of(a) == 0);

  socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s);
  posix_spawn_file_actions_init(&acts);
  posix_spawn_file_actions_adddup2(&acts, s[1], 5);
  st = posix_spawn(&a, self, &acts, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&acts);
  close(s[1]);
  check("a child with a socket as 5", st == 0);
  pf.fd = s[0];
  pf.events = POLLIN;
  check("there and back", write(s[0], "ping", 4) == 4 && poll(&pf, 1, 20000) == 1 && pf.revents == POLLIN &&
                              recv(s[0], t, 2, MSG_PEEK) == 2 && read(s[0], t, sizeof t) == 4 && !memcmp(t, "ping", 4));
  memset(t, 'x', sizeof t);
  for (int i = 0; i < 12; i++)
    if ((k = write(s[0], t, sizeof t)) > 0)
      n += (size_t)k;
  shutdown(s[0], SHUT_WR);
  while ((k = read(s[0], t, sizeof t)) > 0)
    n -= (size_t)k;
  st = status_of(a);
  check("96000 bytes, and the end", k == 0 && n == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 6);
  close(s[0]);

  socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s);
  a = start(-1, s[1], -1, "sleep", NULL);
  close(s[1]);
  kill(a, SIGKILL);
  st = status_of(a);
  check("the end of a killed one", read(s[0], t, 1) == 0 && WIFSIGNALED(st));
  close(s[0]);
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

  s = 0;
  two_pipes(&s);
  check("poll on two pipes", s);
  s = 0;
  if (pthread_create(&th, NULL, two_pipes, &s) == 0)
    pthread_join(th, NULL);
  check("the same from a thread", s);

  pipe2(p, O_CLOEXEC);
  a = start(-1, p[1], -1, "parent", NULL);
  close(p[1]);
  t = all(p[0]);
  check("getppid, getpgid", atol(t) == (long)getpid() && getpgid(a) == a && status_of(a) == 0);

  fd = open("spawn.tmp", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  write(fd, "head\n", 5);
  s = status_of(start(-1, fd, -1, "count", "2"));
  write(fd, "tail\n", 5);
  lseek(fd, 0, SEEK_SET);
  check("one position for a file", s == 0 && !strcmp(all(fd), "head\n1\n2\ntail\n"));
  unlink("spawn.tmp");

  sockets();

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
  a = start(-1, -1, -1, "sleep", NULL);
  mac_spawn_kind(a, 10000);
  check("a request to quit", ask_to_quit(a) == 0);
  s = status_of(a);
  check("ends a sleeping program", WIFSIGNALED(s) && WTERMSIG(s) == SIGTERM);
  pipe2(p, O_CLOEXEC);
  a = start(-1, p[1], -1, "close", NULL);
  b = start(-1, p[1], -1, "holds", NULL);
  close(p[1]);
  t = all(p[0]);
  check("stdout closed, or locked, at exit", status_of(a) == 0 && status_of(b) == 0 && strstr(t, "closed\n") &&
                                                 strstr(t, "held\n"));
  s = 0;
  {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 70001);
    if (pthread_create(&th, &attr, aligned, &s) == 0)
      pthread_join(th, NULL);
  }
  check("a stack of an odd size", s);
  s = status_of(start(-1, -1, -1, "abort", NULL));
  check("abort", s > 0);

  s = -1;
  if (pthread_create(&th, NULL, in_a_thread, &s) == 0)
    pthread_join(th, NULL);
  check("from a thread", WIFEXITED(s) && WEXITSTATUS(s) == 7);

  locks();
  interrupts();

  scripts();

  self = "spawn-dies";
  if (access(self, F_OK) == 0) {
    s = status_of(start(-1, -1, -1, "args", NULL));
    check("a tool that dies at its start", WIFSIGNALED(s) && WTERMSIG(s) == SIGKILL);
  }

  self = "no such program";
  check("ENOENT", start(-1, -1, -1, "args", NULL) < 0 && errno == ENOENT);
  check("ECHILD", waitpid(-1, &s, 0) < 0 && errno == ECHILD);
}

int main(int argc, char **argv) {
  if (argc > 1)
    return child(argc, argv);
  self = realpath(argv[0], NULL); /* on 68k argv[0] is only the name */
  if (!self)
    self = argv[0];
  parent();
  printf(failed ? "FAILED\n" : "all ok\n");
  return failed;
}
