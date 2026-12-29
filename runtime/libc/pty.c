/* openpty: a terminal that a program makes for the programs it starts, as an
 * SSH server or a terminal window does (PowerPC; proc.h has the tables).
 *
 * For the programs on it (the slave side) it is a console that another
 * program serves: the same struct sh_con that a parent's console has, so
 * programs built with an older library work on it too. This file is the
 * other side. The program with the master descriptor does the terminal's
 * work whenever it reads, writes or polls that descriptor: it edits and
 * echoes the line that is typed, gives a finished line to the program that
 * reads, and makes signals of Control-C and Control-\. The settings
 * (tcsetattr) and the size are in shared memory, for both sides.
 *
 * What is typed waits here and goes over one line at a time, when a program
 * asks. So a shell that reads ahead does not take the lines that are for the
 * program it is about to start.
 *
 * There is no job control: Control-Z does nothing, and a signal goes to every
 * program on the terminal and to those they started.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#if defined(__powerpc__)
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

/* What is typed: bytes, and marks between them. */
enum { MARK_EOF = 256, MARK_END = 257 }; /* the end of the input; of a read */
enum { QUEUE = 8192 };

struct master {
  struct sh_pty *p;             /* first (proc.h) */
  int head, done, len;          /* q[head..done) are finished lines, [done..len) is edited */
  int held;                     /* a byte that the last read had no room for, or -1 */
  unsigned short q[QUEUE];
};

static void echo(struct master *m, const char *s, size_t n) {
  __mac_ring_write(m->p->con->out, s, n); /* full: the program's output is what counts */
}

/* How a typed byte shows: a control character as ^X. Gives its columns. */
static int shown(int c, char *s) {
  if (c == '\t') {
    s[0] = ' ';
    return 1;
  }
  if (c < 32 || c == 127) {
    s[0] = '^';
    s[1] = (char)(c ^ 64);
    return 2;
  }
  s[0] = (char)c;
  return 1;
}

static int utf8_tail(int c) {
  return (c & 0xC0) == 0x80;
}

/* Takes the last character off the edited line. */
static void rub_out(struct master *m, tcflag_t lflag) {
  char s[2];
  int c, wide = 1;
  if (m->len == m->done)
    return;
  while ((c = m->q[--m->len]), utf8_tail(c) && m->len > m->done)
    ;
  if (c < 128)
    wide = shown(c, s);
  if ((lflag & (ECHO | ECHOE)) == (ECHO | ECHOE))
    while (wide--)
      echo(m, "\b \b", 3);
}

static void clear_ring(struct sh_pipe *r) {
  char buf[256];
  while (__mac_ring_read(r, buf, sizeof buf) > 0)
    ;
}

/* Gives the programs what they can have now. */
static void pump(struct master *m) {
  struct sh_pty *p = m->p;
  struct sh_con *c = p->con;
  char buf[256];
  int n = 0;
  if (p->flush) {
    p->flush = 0;
    m->head = m->done = m->len = 0;
  }
  if (!(p->t.c_lflag & ICANON)) {
    /* All of it, also a line that was begun before the mode changed. */
    while (m->head < m->len) {
      int v = m->q[m->head];
      if (v != MARK_END) {
        buf[0] = v == MARK_EOF ? (char)p->t.c_cc[VEOF] : (char)v;
        if (!__mac_ring_write(c->in, buf, 1))
          break;
      }
      m->head++;
    }
    if (m->done < m->head)
      m->done = m->head;
  } else if (c->want && !c->in->len && !c->eof && m->head < m->done) {
    int v;
    do {
      v = m->q[m->head++];
      if (v < 256)
        buf[n++] = (char)v;
      if (n == (int)sizeof buf || (n && (v >= 256 || v == '\n' || m->head == m->done))) {
        __mac_ring_write(c->in, buf, (size_t)n); /* a line is shorter than the ring */
        n = 0;
      }
    } while (v < 256 && v != '\n' && m->head < m->done);
    if (v == MARK_EOF) {
      c->eof = 1;
      __mac_changed();
    }
    c->want = 0;
  }
  if (m->head == m->len)
    m->head = m->done = m->len = 0;
}

/* Is there room for one more in the queue? */
static int room(struct master *m) {
  if (m->len == QUEUE && m->head) {
    memmove(m->q, m->q + m->head, (size_t)(m->len - m->head) * sizeof *m->q);
    m->len -= m->head;
    m->done -= m->head;
    m->head = 0;
  }
  return m->len < QUEUE;
}

/* A character that makes a signal: gives the signal, or 0. */
static int signal_of(const struct termios *t, int c) {
  if (!(t->c_lflag & ISIG) || !c)
    return 0;
  return c == t->c_cc[VINTR] ? SIGINT : c == t->c_cc[VQUIT] ? SIGQUIT : 0;
}

/* One typed byte. Gives 0 when there is no room for it now. */
static int type(struct master *m, int c) {
  const struct termios *t = &m->p->t;
  tcflag_t l = t->c_lflag;
  struct sh_con *con = m->p->con;
  char s[2];
  int sig = signal_of(t, c);
  if (sig) {
    if (!(l & NOFLSH)) {
      m->head = m->done = m->len = 0;
      clear_ring(con->in);
      clear_ring(con->out);
      con->eof = 0;
    }
    if (l & ECHO)
      echo(m, s, (size_t)shown(c, s));
    __mac_con_signal(con, sig);
    return 1;
  }
  if ((l & ISIG) && c && c == t->c_cc[VSUSP])
    return 1;
  if (c == '\r') {
    if (t->c_iflag & IGNCR)
      return 1;
    if (t->c_iflag & ICRNL)
      c = '\n';
  } else if (c == '\n' && (t->c_iflag & INLCR)) {
    c = '\r';
  }
  if (!(l & ICANON)) {
    if (!room(m))
      return 0;
    m->q[m->len++] = (unsigned short)c;
    m->done = m->len;
    if (l & ECHO)
      echo(m, (char[]){(char)c}, 1);
    return 1;
  }
  if (c && (c == t->c_cc[VERASE] || c == 8 || c == 127)) {
    rub_out(m, l);
    return 1;
  }
  if (c && c == t->c_cc[VKILL]) {
    while (m->len > m->done)
      rub_out(m, l);
    return 1;
  }
  if (c == 23 && (l & IEXTEN)) { /* Control-W: a word */
    while (m->len > m->done && m->q[m->len - 1] == ' ')
      rub_out(m, l);
    while (m->len > m->done && m->q[m->len - 1] != ' ')
      rub_out(m, l);
    return 1;
  }
  if (!room(m)) {
    if (m->done)
      return 0;
    if (c != '\n')              /* a line as long as the queue: the rest is lost */
      return echo(m, "\a", 1), 1;
    m->len--;
  }
  if (c && c == t->c_cc[VEOF]) {
    m->q[m->len] = m->len == m->done ? MARK_EOF : MARK_END;
    m->done = ++m->len;
    return 1;
  }
  m->q[m->len++] = (unsigned short)c;
  if (c == '\n') {
    if (l & (ECHO | ECHONL))
      echo(m, "\n", 1);
    m->done = m->len;
  } else if (l & ECHO) {
    echo(m, s, (size_t)shown(c, s));
  }
  return 1;
}

static long master_write(void *obj, const void *buf, size_t n, int nonblock) {
  struct master *m = obj;
  const unsigned char *b = buf;
  size_t i = 0;
  for (;;) {
    while (i < n && type(m, b[i]))
      i++;
    pump(m);
    if (i == n)
      return (long)n;
    if (type(m, b[i])) {        /* the pump made room */
      i++;
      continue;
    }
    /* The queue is full, which must not keep an interrupt from the
       programs. It drops what was typed before it, too. */
    if (!(m->p->t.c_lflag & NOFLSH)) {
      size_t k;
      for (k = i; k < n && !signal_of(&m->p->t, b[k]); k++)
        ;
      if (k < n) {
        i = k;
        continue;
      }
    }
    if (nonblock) {
      if (i)
        return (long)i;
      errno = EAGAIN;
      return -1;
    }
    __mac_wait();
  }
}

/* Is a program (or a descriptor of this one) on the terminal? */
static int in_use(struct sh_pty *p) {
  return p->slaves > 0 || __mac_con_busy(p->con);
}

static long master_read(void *obj, void *buf, size_t n, int nonblock) {
  struct master *m = obj;
  struct sh_con *c = m->p->con;
  char *b = buf;
  size_t put = 0;
  if (n == 0)
    return 0;
  for (;;) {
    int last = !in_use(m->p);   /* before the look at the data */
    if (m->held >= 0) {
      b[put++] = (char)m->held;
      m->held = -1;
    }
    while (put < n) {
      char part[512];
      size_t i, want = (n - put + 1) / 2;
      int crlf = (m->p->t.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR); /* before the read: see tcsetattr */
      long got = __mac_ring_read(c->out, part, want < sizeof part ? want : sizeof part);
      if (got <= 0)
        break;
      for (i = 0; i < (size_t)got; i++) {
        if (part[i] == '\n' && crlf)
          b[put++] = '\r';
        if (put < n)
          b[put++] = part[i];
        else                    /* only the last one, after its \r */
          m->held = (unsigned char)part[i];
      }
    }
    pump(m);
    if (put || last)
      return (long)put;
    if (nonblock) {
      errno = EAGAIN;
      return -1;
    }
    __mac_wait();
  }
}

static short master_ready(void *obj) {
  struct master *m = obj;
  pump(m);
  return (m->p->con->out->len || m->held >= 0 ? POLLIN : 0) | (room(m) ? POLLOUT : 0) |
         (in_use(m->p) ? 0 : POLLHUP);
}

/* The terminal is gone: its programs get SIGHUP, and a read gives the end. */
static int master_close(void *obj) {
  struct master *m = obj;
  __mac_con_signal(m->p->con, SIGHUP);
  m->p->con->owner = 0;
  m->p->master = 0;
  __mac_pty_drop(m->p);
  free(m);
  return 0;
}

static long master_nread(void *obj) {
  return (long)((struct master *)obj)->p->con->out->len;
}

static const struct __mac_fd_ops master_ops = {master_read,  master_write, master_ready, master_close,
                                               master_nread, S_IFCHR,      NULL,         NULL, NULL, NULL};

static void resized(struct sh_pty *p) {
  __mac_con_signal(p->con, SIGWINCH);
}

static const struct termios plain = {
  .c_iflag = BRKINT | ICRNL | IXON,
  .c_oflag = OPOST | ONLCR,
  .c_cflag = CS8 | CREAD | HUPCL,
  .c_lflag = ECHO | ECHOE | ECHOK | ICANON | IEXTEN | ISIG,
  .c_cc = {[VEOF] = 4, [VERASE] = 127, [VINTR] = 3, [VKILL] = 21, [VMIN] = 1, [VQUIT] = 28, [VSTART] = 17,
           [VSTOP] = 19, [VSUSP] = 26},
  .c_ispeed = B38400,
  .c_ospeed = B38400,
};

int openpty(int *master, int *slave, char *name, const struct termios *t, const struct winsize *size) {
  struct master *m;
  struct sh_pty *p;
  int e;
  if (name)
    *name = 0;
  if (!(m = malloc(sizeof *m)) || !(p = __mac_pty_new())) {
    free(m);
    errno = ENOMEM;
    return -1;
  }
  __mac_pty_ops = &master_ops;
  __mac_pty_resized = resized;
  p->t = t ? *t : plain;
  p->size = size ? *size : (struct winsize){24, 80};
  m->p = p;
  m->head = m->done = m->len = 0;
  m->held = -1;
  if ((*master = __mac_fd_new(&master_ops, m, O_RDWR)) < 0) {
    e = errno;
    p->slaves = 0;
    master_close(m);
    errno = e;
    return -1;
  }
  if ((*slave = __mac_fd_new(&__mac_rcon_ops, p->con, O_RDWR)) < 0) {
    e = errno;
    p->slaves = 0;
    close(*master);
    errno = e;
    return -1;
  }
  return 0;
}
#endif
