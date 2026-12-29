/* Checks SIGCHLD, pause and socketpair on the Mac: run it with its own path, in a program that posix_spawn started
 * (a shell) or with a console. Prints PASS or FAIL. Built with and without --main-task by whoever runs it. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static int bad;
static volatile sig_atomic_t count, pipes;
static int wake[2];

static void check(const char *what, int ok) {
  if (!ok)
    bad++;
  printf("%s %s\n", ok ? "ok  " : "BAD ", what);
  fflush(stdout);
}

static long now(void) {
  struct timeval t;
  gettimeofday(&t, NULL);
  return t.tv_sec * 1000 + t.tv_usec / 1000;
}

static void ended(int sig) {
  (void)sig;
  count++;
  if (pipes)
    write(wake[1], "x", 1);
}

static pid_t start(const char *self, const char *code) {
  char *args[] = {(char *)self, "child", (char *)code, NULL};
  pid_t pid = -1;
  return posix_spawn(&pid, self, NULL, NULL, args, environ) ? -1 : pid;
}

static void *echo(void *arg) {
  int fd = *(int *)arg;
  static char buf[3000];
  long n;
  while ((n = read(fd, buf, sizeof buf)) > 0)
    if (write(fd, buf, (size_t)n) != n)
      break;
  shutdown(fd, SHUT_WR);
  return NULL;
}

static void pairs(void) {
  static char out[100000], in[100000];
  int s[2], i, n = 0;
  size_t put = 0, got = 0;
  char b[16];
  struct pollfd p;
  pthread_t t;
  struct timeval tv = {0, 200000};
  long since;
  check("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0 && s[0] >= 3 && s[1] > s[0]);
  check("both ways", write(s[0], "one", 3) == 3 && send(s[1], "four", 4, 0) == 4 && read(s[1], b, sizeof b) == 3 &&
                         memcmp(b, "one", 3) == 0 && recv(s[0], b, sizeof b, 0) == 4 && memcmp(b, "four", 4) == 0);
  p.fd = s[0];
  p.events = POLLIN | POLLOUT;
  check("poll: only room", poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
  write(s[1], "abc", 3);
  check("poll: data", poll(&p, 1, 0) == 1 && p.revents == (POLLIN | POLLOUT));
  check("FIONREAD", ioctl(s[0], FIONREAD, &n) == 0 && n == 3);
  check("peek", recv(s[0], b, 2, MSG_PEEK) == 2 && recv(s[0], b, sizeof b, 0) == 3 && memcmp(b, "abc", 3) == 0);
  fcntl(s[0], F_SETFL, O_NONBLOCK);
  check("empty: EAGAIN", read(s[0], b, 1) == -1 && errno == EAGAIN);
  for (i = 0; i < 100 && (n = (int)write(s[0], out, 1000)) > 0; i++)
    put += (size_t)n;
  check("full: EAGAIN", n == -1 && errno == EAGAIN && put >= 4096 && poll(&p, 1, 0) == 0);
  while (got < put && (n = (int)read(s[1], in, sizeof in)) > 0)
    got += (size_t)n;
  check("all of it", got == put);
  setsockopt(s[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  since = now();
  check("SO_RCVTIMEO", read(s[1], b, 1) == -1 && errno == EAGAIN && now() - since >= 150 && now() - since < 2000);
  close(s[0]);
  check("the end", read(s[1], b, 1) == 0);
  signal(SIGPIPE, SIG_IGN);
  check("EPIPE", write(s[1], "x", 1) == -1 && errno == EPIPE);
  signal(SIGPIPE, SIG_DFL);
  close(s[1]);

  check("nonblocking pair", socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, s) == 0 &&
                                read(s[0], b, 1) == -1 && errno == EAGAIN &&
                                fcntl(s[0], F_GETFD) == FD_CLOEXEC && fcntl(s[1], F_GETFD) == FD_CLOEXEC);
  close(s[0]);
  close(s[1]);
  check("other types refused", socketpair(AF_UNIX, SOCK_DGRAM, 0, s) == -1 && socketpair(AF_INET, SOCK_STREAM, 0, s) == -1);

  for (i = 0; i < (int)sizeof out; i++)
    out[i] = (char)(i * 7 + i / 251);
  socketpair(AF_UNIX, SOCK_STREAM, 0, s);
  pthread_create(&t, NULL, echo, &s[1]);
  fcntl(s[0], F_SETFL, O_NONBLOCK);
  put = got = 0;
  since = now();
  p.fd = s[0];
  while (got < sizeof in && now() - since < 20000) {
    long k;
    p.events = (short)(POLLIN | (put < sizeof out ? POLLOUT : 0));
    if (poll(&p, 1, 1000) <= 0)
      break;
    if ((p.revents & POLLOUT) && (k = write(s[0], out + put, sizeof out - put)) > 0 && (put += (size_t)k) == sizeof out)
      shutdown(s[0], SHUT_WR);
    if ((p.revents & POLLIN) && (k = read(s[0], in + got, sizeof in - got)) >= 0)
      got += (size_t)k;
  }
  check("100000 bytes to a thread and back", got == sizeof in && memcmp(in, out, sizeof in) == 0);
  printf("     in %ld ms\n", now() - since);
  close(s[0]);
  pthread_join(t, NULL);
  close(s[1]);
}

static void children(const char *self) {
  struct sigaction a;
  struct pollfd p;
  pid_t pid;
  long since;
  int st, i, n;
  char b[8];
  memset(&a, 0, sizeof a);
  a.sa_handler = ended;
  sigaction(SIGCHLD, &a, NULL);
  pid = start(self, "3");
  check("start", pid > 0);
  usleep(1500000);
  check("one signal for one child", count == 1);
  check("its status", waitpid(pid, &st, WNOHANG) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 3);
  usleep(300000);
  check("no second one", count == 1);

  socketpair(AF_UNIX, SOCK_STREAM, 0, wake);
  pipes = 1;
  for (i = n = 0; i < 4; i++) {
    pid = start(self, "0");
    since = now();
    p.fd = wake[0];
    p.events = POLLIN;
    if (poll(&p, 1, 5000) == 1 && read(wake[0], b, 1) == 1 && waitpid(pid, &st, WNOHANG) == pid)
      n++;
    printf("     noticed %ld ms after the start\n", now() - since);
  }
  check("poll wakes for each child (a handler that writes)", n == 4);

  since = now();
  for (i = 0; i < 4; i++)
    start(self, "2");
  for (n = 0; n < 4 && now() - since < 8000;) {
    if (poll(&p, 1, 4000) != 1)
      break;                    /* a child ended and nothing said so */
    while (poll(&p, 1, 0) == 1)
      read(wake[0], b, 1);
    while (waitpid(-1, &st, WNOHANG) > 0)
      n++;
  }
  check("four at once: a signal for each that is left", n == 4);
  printf("     in %ld ms\n", now() - since);
  pipes = 0;

  for (i = 0; i < 3; i++)
    start(self, "1");
  since = now();
  for (n = 0; n < 3 && now() - since < 8000;) {
    while (waitpid(-1, &st, WNOHANG) > 0)
      n++;
    usleep(20000);
  }
  check("three at once are all waited for", n == 3 && waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);

  start(self, "late"); /* or its signal can come before pause */
  since = now();
  check("pause ends with EINTR", pause() == -1 && errno == EINTR && now() - since < 5000);
  while (waitpid(-1, &st, 0) > 0)
    ;

  n = count;
  pid = fork();
  if (pid == 0)
    _exit(5);
  usleep(300000);
  check("a child of fork", count == n + 1 && waitpid(pid, &st, 0) == pid && WEXITSTATUS(st) == 5);

  signal(SIGCHLD, SIG_IGN);
  n = count;
  pid = start(self, "0");
  check("ignored: only waitpid", waitpid(pid, &st, 0) == pid && count == n);
  signal(SIGCHLD, SIG_DFL);
  pid = start(self, "0");
  check("default: only waitpid", waitpid(pid, &st, 0) == pid && count == n);
}

/* The functions, not <signal.h>'s macros. */
static int sets(void) {
  int (*empty)(sigset_t *) = sigemptyset, (*fill)(sigset_t *) = sigfillset;
  int (*add)(sigset_t *, int) = sigaddset, (*del)(sigset_t *, int) = sigdelset;
  int (*is)(const sigset_t *, int) = sigismember;
  sigset_t s;
  return !fill(&s) && is(&s, SIGCHLD) == 1 && !del(&s, SIGCHLD) && is(&s, SIGCHLD) == 0 && !empty(&s) &&
         is(&s, SIGINT) == 0 && !add(&s, SIGINT) && is(&s, SIGINT) == 1 && add(&s, 1000) == -1 && errno == EINVAL;
}

int main(int argc, char **argv) {
  if (argc > 2 && !strcmp(argv[1], "child")) {
    if (!strcmp(argv[2], "late"))
      usleep(500000);
    return atoi(argv[2]);
  }
  check("the functions for signal sets", sets());
  pairs();
  children(argv[0]);
  puts(bad ? "FAIL" : "PASS");
  return bad != 0;
}
