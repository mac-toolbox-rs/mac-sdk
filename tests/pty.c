/* Checks the terminals of openpty (PowerPC). The first part has both sides
 * in this program, and runs in tools/simppc.py. The second starts this
 * program on a terminal: it needs Mac OS 8.6 or later, and an argument or a
 * file "pty programs" next to the program. The lines are in "pty Output"; "all ok" is
 * the last.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <macspawn.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
void cfmakeraw(struct termios *t);
static int bad, m, s;

static void show(const char *b, long n) {
  putchar('"');
  for (long i = 0; i < n; i++)
    if (b[i] < 32 || b[i] == 127)
      printf("\\%o", b[i] & 255);
    else
      putchar(b[i]);
  putchar('"');
}

static void same(const char *what, const char *got, long n, const char *want) {
  int ok = n == (long)strlen(want) && !memcmp(got, want, (size_t)n);
  printf("%s: ", what);
  if (ok) {
    puts("ok");
    return;
  }
  bad++;
  show(got, n);
  printf(", not ");
  show(want, (long)strlen(want));
  putchar('\n');
}

static void check(const char *what, long got, long want) {
  printf("%s: ", what);
  if (got == want)
    puts("ok");
  else
    bad++, printf("%ld, not %ld (errno %d)\n", got, want, errno);
}

static void type(const char *text) {
  if (write(m, text, strlen(text)) != (long)strlen(text))
    bad++, printf("write failed: %d\n", errno);
}

/* What the terminal shows now. */
static void screen(const char *what, const char *want) {
  char b[600];
  struct pollfd p = {m, POLLIN, 0};
  long n = poll(&p, 1, 0) > 0 && (p.revents & POLLIN) ? read(m, b, sizeof b) : 0;
  same(what, b, n, want);
}

/* What a program on it reads: poll asks for a line, the master's poll gives it. */
static void line(const char *what, const char *want) {
  char b[600];
  struct pollfd p = {s, POLLIN, 0}, q = {m, POLLIN, 0};
  long n = -1;
  poll(&p, 1, 0);
  poll(&q, 1, 0);
  if (poll(&p, 1, 0) > 0)
    n = read(s, b, sizeof b);
  if (n < 0)
    n = 0, b[n++] = '?';
  same(what, b, n, want);
}

static void here(void) {
  struct termios t, was;
  struct winsize z = {50, 132};
  char b[8];
  static char big[20000];
  int m2, s2;
  long n, total;
  check("openpty", openpty(&m, &s, NULL, NULL, &z), 0);
  check("isatty", isatty(s), 1);
  check("not isatty", isatty(m) ? 0 : errno, ENOTTY);
  memset(&z, 0, sizeof z);
  check("size", ioctl(s, TIOCGWINSZ, &z) == 0 ? z.ws_row * 1000L + z.ws_col : -1, 50132);
  z.ws_col = 90;
  ioctl(m, TIOCSWINSZ, &z);
  check("new size", tcgetwinsize(s, &z) == 0 ? z.ws_col : -1, 90);
  check("no terminal", tcgetattr(1, &t) == 0 ? 0 : errno, ENOTTY);

  line("nothing typed", "?");
  type("one\r");
  screen("echo", "one\r\n");
  line("a line", "one\n");
  type("two\rthree\r");
  line("one line at a time", "two\n");
  line("the next", "three\n");
  screen("echo of two", "two\r\nthree\r\n");
  type("abcx\177\177d\r");
  screen("erase", "abcx\b \b\b \bd\r\n");
  line("erased", "abd\n");
  type("caf\303\251\177e\r");
  screen("erase a character of two bytes", "caf\303\251\b \be\r\n");
  line("cafe", "cafe\n");
  type("rubbish\025ls -l\027-a\r");
  line("Control-U and Control-W", "ls -a\n");
  screen("their echo", "rubbish\b \b\b \b\b \b\b \b\b \b\b \b\b \bls -l\b \b\b \b-a\r\n");
  type("half");
  line("half a line", "?");
  type("\004");
  line("Control-D after text", "half");
  screen("its echo", "half");
  type("\004next\r");
  line("Control-D", "");
  line("after the end", "next\n");
  screen("its echo", "next\r\n");
  type("gone\003");
  screen("Control-C", "^C");
  line("the line is gone", "?");
  write(s, "a\nb\n", 4);
  check("one byte", read(m, b, 1), 1);
  check("one more", read(m, b + 1, 1), 1);
  check("and one", read(m, b + 2, 1), 1);
  same("newlines", b, 3, "a\r\n");
  screen("the rest", "b\r\n");

  check("tcgetattr", tcgetattr(s, &was), 0);
  t = was;
  cfmakeraw(&t);
  t.c_oflag |= OPOST;
  type("early");
  check("raw", tcsetattr(s, TCSANOW, &t), 0);
  screen("echo before raw", "early");
  line("typed before raw", "early");
  type("\033[A\003\r\004");
  line("raw keys", "\033[A\003\r\004");
  screen("no echo", "");
  t.c_cc[VMIN] = 0;
  t.c_cc[VTIME] = 1;
  tcsetattr(s, TCSANOW, &t);
  check("a read with a time limit", read(s, b, sizeof b), 0);
  type("lost");
  tcsetattr(s, TCSAFLUSH, &was);
  line("flushed", "?");
  t = was;
  t.c_lflag &= ~(tcflag_t)ECHO;
  tcsetattr(s, TCSANOW, &t);
  type("secret\r");
  screen("a password", "");
  line("it is read", "secret\n");
  tcsetattr(s, TCSANOW, &was);

  /* More than the queue holds: not lost, and an interrupt still gets through. */
  for (n = 0; n < (long)sizeof big; n++)
    big[n] = n % 50 == 49 ? '\r' : 'x';
  fcntl(m, F_SETFL, O_NONBLOCK);
  total = write(m, big, sizeof big);
  check("a long paste stops", total > 4000 && total < (long)sizeof big, 1);
  check("then", write(m, "y", 1) < 0 ? errno : 0, EAGAIN);
  check("an interrupt", write(m, "\003", 1), 1);
  line("all is gone", "?");
  screen("only that is left", "^C");

  check("a second one", openpty(&m2, &s2, NULL, NULL, NULL), 0);
  write(s2, "2", 1);
  check("apart", read(m2, b, sizeof b) == 1 && b[0] == '2', 1);
  close(s2);
  check("its end", read(m2, b, sizeof b), 0);
  close(m2);
  for (n = total = 0; n < 40 && openpty(&m2, &s2, NULL, NULL, NULL) == 0; n++) {
    close(n & 1 ? m2 : s2);     /* the other side reads the end */
    total += read(n & 1 ? s2 : m2, b, sizeof b) == 0;
    close(n & 1 ? s2 : m2);
  }
  check("40 more", total, 40);
  close(s);
  close(m);
}

/* ---- programs on a terminal ---- */

static void cancel(int sig) {
  (void)sig;
  mac_cancel_io(1);
}

static volatile int sizes;
static void sized(int sig) {
  (void)sig;
  sizes++;
}

static int child(const char *what) {
  char b[200];
  if (!strcmp(what, "cat")) {
    while (fgets(b, sizeof b, stdin))
      printf("[%.*s]\n", (int)strcspn(b, "\n"), b);
    puts("end");
    return 5;
  }
  if (!strcmp(what, "tty")) {
    struct winsize z = {0, 0};
    tcgetwinsize(1, &z);
    printf("%d %d %d %d\n", isatty(0), isatty(1), isatty(2), z.ws_col);
    return 0;
  }
  if (!strcmp(what, "flood"))
    for (;;)
      puts("0123456789012345678901234567890123456789");
  if (!strcmp(what, "cancel")) {
    /* as a shell stops a tool that it runs as a call */
    struct timespec t = {30, 0};
    int sleeps, reads;
    signal(SIGINT, cancel);
    puts("ready");
    fflush(stdout);
    sleeps = nanosleep(&t, NULL) == -1 && errno == ECANCELED && write(1, b, 1) == -1 && errno == ECANCELED;
    mac_cancel_io(0);
    puts("again");
    fflush(stdout);
    reads = read(0, b, 9) == -1 && errno == ECANCELED;
    mac_cancel_io(0);
    puts("done");
    return sleeps && reads ? 4 : 9;
  }
  if (!strcmp(what, "sizes")) {
    struct pollfd p = {0, POLLIN, 0};
    struct winsize z = {0, 0};
    signal(SIGWINCH, sized);
    puts("ready");
    fflush(stdout);
    check("a read", read(0, b, 9) == -1 ? errno : 0, EINTR);
    fflush(stdout);
    check("a poll", poll(&p, 1, -1) == -1 ? errno : 0, EINTR);
    fflush(stdout);
    tcgetwinsize(0, &z);
    return read(0, b, 9) == 2 && sizes == 2 ? z.ws_col : 9;
  }
  sleep(60);
  return 0;
}

static char *self;
static pid_t start(char *what) {
  char *argv[] = {"pty", what, NULL};
  posix_spawn_file_actions_t a;
  pid_t pid = -1;
  int e, high;
  openpty(&m, &s, NULL, NULL, NULL);
  posix_spawn_file_actions_init(&a);
  high = fcntl(s, F_DUPFD_CLOEXEC, 40);  /* one that a child cannot have itself */
  check("a high descriptor", high, 40);
  for (int i = 0; i < 3; i++)
    posix_spawn_file_actions_adddup2(&a, high, i);
  posix_spawn_file_actions_addclose(&a, m);
  posix_spawn_file_actions_addclose(&a, s);
  e = posix_spawn(&pid, self, &a, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&a);
  close(s);
  close(high);
  check("start", e, 0);
  return pid;
}

/* Everything the program shows until it ends (or until text is there). */
static void until(const char *what, const char *text, const char *want) {
  static char b[70000];
  long n = 0, got;
  time_t end = time(NULL) + 20;
  while (time(NULL) < end && n < 60000 && !(text && n && (b[n] = 0, strstr(b, text)))) {
    struct pollfd p = {m, POLLIN, 0};
    if (poll(&p, 1, 1000) <= 0)
      continue;
    if ((got = read(m, b + n, sizeof b - 1 - (size_t)n)) <= 0)
      break;
    n += got;
  }
  if (want)
    same(what, b, n, want);
  else
    printf("%s: %ld bytes\n", what, n);
}

static void programs(void) {
  int status = 0;
  pid_t pid = start("tty");
  until("a terminal", NULL, "1 1 1 80\r\n");
  check("its status", waitpid(pid, &status, 0) == pid ? status : -1, 0);
  close(m);

  pid = start("cat");
  type("one\rtwo\r\004");
  until("lines", NULL, "one\r\ntwo\r\n[one]\r\n[two]\r\nend\r\n");
  check("its status", waitpid(pid, &status, 0) == pid ? status >> 8 : -1, 5);
  close(m);

  pid = start("flood");
  until("much output", "none", NULL);
  type("\003");
  until("Control-C", NULL, NULL);
  check("SIGINT", waitpid(pid, &status, 0) == pid ? status : -1, SIGINT);
  close(m);

  pid = start("cancel");
  until("waits", "ready\r\n", "ready\r\n");
  type("\003");
  until("a sleep is over", "again\r\n", NULL);
  type("\003");
  until("and a read", "done\r\n", NULL);
  check("its status", waitpid(pid, &status, 0) == pid ? status >> 8 : -1, 4);
  close(m);

  pid = start("sizes");
  until("waits", "ready\r\n", "ready\r\n");
  for (int i = 0; i < 2; i++) {
    struct winsize z = {24, (unsigned short)(90 + i)};
    usleep(300000);             /* it is in its wait */
    ioctl(m, TIOCSWINSZ, &z);
    ioctl(m, TIOCSWINSZ, &z);   /* the same size: no second signal */
    until("a new size", "ok\r\n", i ? "a poll: ok\r\n" : "a read: ok\r\n");
  }
  type("a\r");
  until("the signals are over", NULL, "a\r\n");
  check("its status", waitpid(pid, &status, 0) == pid ? status >> 8 : -1, 91);
  close(m);

  pid = start("sleep");
  usleep(500000);
  struct winsize big = {50, 200};
  ioctl(m, TIOCSWINSZ, &big);   /* no handler: nothing happens */
  usleep(300000);
  check("it goes on", waitpid(pid, &status, WNOHANG), 0);
  close(m);
  check("SIGHUP", waitpid(pid, &status, 0) == pid ? status : -1, SIGHUP);
}

int main(int argc, char **argv) {
  self = argv[0];
  if (argc > 1 && strcmp(argv[1], "-p"))
    return child(argv[1]);
  setvbuf(stdout, NULL, _IOLBF, 0);
  here();
  if (argc > 1 || access("pty programs", F_OK) == 0)
    programs();
  printf(bad ? "%d bad\n" : "all ok\n", bad);
  return bad != 0;
}
