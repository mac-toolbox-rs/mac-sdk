/* The console as a window: what a program writes to stdout and stderr
 * shows in a window in Monaco 9, and stdin reads the lines typed into it.
 * tools/macapp.py links it in place of the console file (console.c and
 * input.c) with --console window.
 *
 * The window opens on the first output or input. It initializes the
 * Toolbox first, unless the program sets _console_toolbox to 0 before
 * then because it has done that itself. Text wraps at the window's
 * width, and the window scrolls up a line when it is full; it keeps no
 * history above that. A block blinks where typing goes while the program
 * reads. Of a terminal's escape sequences the window follows those that
 * move the cursor (CSI A, B, C, D, G, H, d, f) and clear (CSI J, K, ESC c),
 * and leaves out the others, such as colors. Typing waits for Return, with Delete to take back a
 * character; Command-D or Command-period, or a click in the close box,
 * is the end of input. When the program ends, the window stays until a
 * key is pressed or the window is clicked, so its output can be read.
 *
 * Text is UTF-8 on the program's side and MacRoman on the screen: output is
 * converted as it is drawn (a character that MacRoman lacks is drawn as
 * '?', bytes that are not UTF-8 are drawn as they are, so MacRoman text still
 * shows), also when a write ends inside a character; a typed character is
 * read as UTF-8. Only the window converts: the console file (console.c) and
 * files keep the bytes the program wrote.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <signal.h>
#include <stdio.h>
#include <AppleEvents.h>
#include <Dialogs.h>
#include <Events.h>
#include <Fonts.h>
#include <Menus.h>
#include <OSUtils.h>
#include <Quickdraw.h>
#include <SegLoad.h>
#include <TextEdit.h>
#include <Windows.h>
#include "../macos.h"
#if defined(__powerpc__)
#include "../mp.h"
#include "../proc.h"
#endif

#define MAXCOLS 80
#define MAXROWS 24
#define MARGIN 4

int _console_toolbox = 1;

static QDGlobals console_qd;
static WindowPtr win;
static RgnHandle scrolled;      /* what ScrollRect uncovers */
static int state;               /* 0 not open yet, 1 open, -1 ended */
static int cols, rows, row, col, height, ascent, width;
static char grid[MAXROWS][MAXCOLS];
static char line[256];          /* typed, not yet read (UTF-8) */
static int have, given, eof;

/* The Unicode characters of MacRoman's 0x80 to 0xFF (Apple's ROMAN.TXT;
   0xDB is the euro sign, as from Mac OS 8.5: older fonts draw the currency
   sign there). One table for both directions. */
static const unsigned short roman_hi[128] = {
  0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
  0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3, 0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
  0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
  0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
  0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB, 0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
  0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
  0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1, 0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
  0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

/* The output's UTF-8 character that a write left unfinished. There is one
   for the window, not one a stream: stdout and stderr (and every thread)
   share it, so bytes of another write that come inside a character are drawn
   after the character's first bytes, which are then drawn as they are. */
static unsigned char u8[4];
static int u8have, u8need;

/* The cursor: a block of the inverse colors, over (cur_row, cur_col). */
static int cur_on, cur_row, cur_col;
static unsigned long cur_when;  /* the tick of its last change */

static void flip_cursor(void) {
  GrafPtr was;
  Rect box;
  GetPort(&was);
  SetPort(win);
  SetRect(&box, (short)(MARGIN + cur_col * width), (short)(MARGIN + cur_row * height),
          (short)(MARGIN + (cur_col + 1) * width), (short)(MARGIN + (cur_row + 1) * height));
  InvertRect(&box);
  SetPort(was);
  cur_on = !cur_on;
  cur_when = TickCount();
}

static void hide_cursor(void) {
  if (cur_on)
    flip_cursor();
}

/* Called again and again while the program reads. */
static void blink_cursor(void) {
  if (cur_on && TickCount() - cur_when < (unsigned long)GetCaretTime())
    return;
  if (!cur_on) {
    if (cur_when && TickCount() - cur_when < (unsigned long)GetCaretTime())
      return;
    cur_row = row;
    cur_col = col < cols ? col : cols - 1;
  }
  flip_cursor();
}

static void draw_row(int r) {
  Rect box;
  SetRect(&box, 0, MARGIN + r * height, MARGIN * 2 + cols * width,
          MARGIN + (r + 1) * height);
  EraseRect(&box);
  MoveTo(MARGIN, MARGIN + r * height + ascent);
  DrawText(grid[r], 0, (short)cols);
}

static void draw_all(void) {
  int r;
  for (r = 0; r < rows; r++)
    draw_row(r);
}

#if defined(__powerpc__)
static int window_idle(int want);
#endif

static void open_window(void) {
  Rect bounds, screen;
  FontInfo fi;
  int i;
  state = -1;
  if (_console_toolbox) {
    InitGraf(&console_qd.thePort);
    InitFonts();
    FlushEvents(everyEvent, 0);
    InitWindows();
    InitMenus();
    TEInit();
    InitDialogs(NULL);
    InitCursor();
    screen = console_qd.screenBits.bounds;
  } else {
    /* The program's own QuickDraw globals: the screen is GrayRgn's box. */
    screen = (**GetGrayRgn()).rgnBBox;
  }
  if (screen.right - screen.left < 200 || screen.bottom - screen.top < 150)
    SetRect(&screen, 0, 0, 512, 342);   /* a Mac Plus */
  SetRect(&bounds, 0, 0, 10, 10);
  win = NewWindow(NULL, &bounds, LMGetCurApName(), false, noGrowDocProc,
                  (WindowPtr)-1, true, 0);
  scrolled = NewRgn();
  if (!win || !scrolled)
    return;
  SetPort(win);
  TextFont(4);                  /* Monaco */
  TextSize(9);
  GetFontInfo(&fi);
  ascent = fi.ascent;
  height = fi.ascent + fi.descent + fi.leading;
  width = fi.widMax;
  if (height <= 0 || width <= 0) {
    ascent = 9;
    height = 11;
    width = 6;
  }
  cols = (screen.right - screen.left - 16 - 2 * MARGIN) / width;
  rows = (screen.bottom - screen.top - 60 - 2 * MARGIN) / height;
  if (cols > MAXCOLS)
    cols = MAXCOLS;
  if (rows > MAXROWS)
    rows = MAXROWS;
  for (i = 0; i < MAXROWS; i++) {
    int j;
    for (j = 0; j < MAXCOLS; j++)
      grid[i][j] = ' ';
  }
  SizeWindow(win, (short)(cols * width + 2 * MARGIN),
             (short)(rows * height + 2 * MARGIN), true);
  MoveWindow(win, (short)(screen.left + 8), (short)(screen.top + 44), true);
  ShowWindow(win);
  state = 1;
#if defined(__powerpc__)
  __mac_console_idle = window_idle;
#endif
}

static void newline(void) {
  col = 0;
  if (row + 1 < rows) {
    row++;
    return;
  }
  /* Full: move every row up one, on the screen too. */
  {
    int r, j;
    Rect box;
    for (r = 0; r + 1 < rows; r++)
      for (j = 0; j < cols; j++)
        grid[r][j] = grid[r + 1][j];
    for (j = 0; j < cols; j++)
      grid[rows - 1][j] = ' ';
    SetRect(&box, 0, MARGIN, MARGIN * 2 + cols * width,
            MARGIN + rows * height);
    ScrollRect(&box, 0, (short)-height, scrolled);
    draw_row(rows - 1);
  }
}

/* An escape sequence that has begun, also in an earlier write. */
static int esc;                 /* 0 none, 1 ESC, 2 CSI, 3 a string, 4 one more character */
static int nparam, param[4];

static void clear_cells(int from, int to) {
  int i;
  for (i = from; i < to; i++)
    grid[i / cols][i % cols] = ' ';
  for (i = from / cols; i * cols < to; i++)
    draw_row(i);
}

static int within(int v, int n) {
  return v < 0 ? 0 : v >= n ? n - 1 : v;
}

/* Takes the next character of an escape sequence. */
static void escape(char c) {
  int a, at, all = rows * cols;
  if (esc == 1) {
    nparam = 0;
    param[0] = param[1] = 0;
    esc = c == '[' ? 2 : c == ']' || c == 'P' ? 3 : c == '(' || c == ')' || c == '#' ? 4 : 0;
    if (c == 'c') {
      row = col = 0;
      clear_cells(0, all);
    }
    return;
  }
  if (esc == 3) {               /* up to BEL, or ESC and a backslash */
    esc = c == 7 ? 0 : c == 27 ? 4 : 3;
    return;
  }
  if (esc == 4) {
    esc = 0;
    return;
  }
  if (c >= '0' && c <= '9') {
    if (param[nparam] < 1000)
      param[nparam] = param[nparam] * 10 + (c - '0');
    return;
  }
  if (c == ';') {
    if (nparam < 3)
      nparam++;
    param[nparam] = 0;
    return;
  }
  if (c < '@')
    return;                     /* "?" and the like */
  esc = 0;
  a = param[0] ? param[0] : 1;
  at = row * cols + (col < cols ? col : cols - 1);
  switch (c) {
  case 'A': row = within(row - a, rows); break;
  case 'B': row = within(row + a, rows); break;
  case 'C': col = within(col + a, cols); break;
  case 'D': col = within(col - a, cols); break;
  case 'G': col = within(a - 1, cols); break;
  case 'd': row = within(a - 1, rows); break;
  case 'H':
  case 'f':
    row = within(a - 1, rows);
    col = within(param[1] - 1, cols);
    break;
  case 'J':
    if (param[0] < 3)           /* 3 is the history, which there is not */
      clear_cells(param[0] ? 0 : at, param[0] == 1 ? at + 1 : all);
    break;
  case 'K':
    if (param[0] < 3)
      clear_cells(param[0] ? row * cols : at, param[0] == 1 ? at + 1 : (row + 1) * cols);
    break;
  }
}

/* Put n characters on the screen, drawing each run on a row at once. */
static void put(const char *p, size_t n) {
  if (n) {
    hide_cursor();
    cur_when = 0;               /* it shows again at once */
  }
  while (n) {
    int start = col, first = row;
    if (esc || *p == 27) {
      if (esc)
        escape(*p);
      else
        esc = 1;
      p++;
      n--;
      continue;
    }
    while (n && *p != 27 && *p != '\n' && *p != '\r' && *p != '\b' && *p != '\t' &&
           col < cols) {
      grid[row][col++] = *p++;
      n--;
    }
    if (col > start) {
      MoveTo((short)(MARGIN + start * width),
             (short)(MARGIN + first * height + ascent));
      DrawText(grid[first], (short)start, (short)(col - start));
    }
    if (!n)
      break;
    if (col >= cols) {
      newline();
      continue;
    }
    if (*p == '\n' || *p == '\r') {
      newline();
    } else if (*p == '\b') {
      if (col > 0) {
        col--;
        grid[row][col] = ' ';
        draw_row(row);
      }
    } else {                    /* tab: to the next multiple of 8 */
      do
        grid[row][col++] = ' ';
      while (col % 8 && col < cols);
    }
    p++;
    n--;
  }
}

/* MacRoman for a Unicode character: '?' when MacRoman lacks it. */
static char to_roman(unsigned long c) {
  int i;
  if (c < 0x80)
    return (char)c;
  for (i = 0; i < 128; i++)
    if (roman_hi[i] == c)
      return (char)(0x80 + i);
  return '?';
}

/* Puts n bytes of UTF-8 as MacRoman. A character may begin in one call and
   end in the next; a sequence that is not UTF-8 is put as it is. */
static void put_utf8(const unsigned char *p, size_t n) {
  char out[64];
  int k = 0, i;
  while (n) {
    unsigned c = *p;
    if (k > (int)sizeof out - 5) {
      put(out, (size_t)k);
      k = 0;
    }
    if (u8need) {
      if ((c & 0xC0) == 0x80) {
        u8[u8have++] = (unsigned char)c;
        p++;
        n--;
        if (u8have == u8need) {
          unsigned long cp = u8need == 2   ? (u8[0] & 0x1FUL) << 6 | (u8[1] & 0x3F)
                             : u8need == 3 ? (u8[0] & 0x0FUL) << 12 | (u8[1] & 0x3FUL) << 6 | (u8[2] & 0x3F)
                                           : (u8[0] & 0x07UL) << 18 | (u8[1] & 0x3FUL) << 12 |
                                                 (u8[2] & 0x3FUL) << 6 | (u8[3] & 0x3F);
          if ((u8need == 3 && (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000))) ||
              (u8need == 4 && (cp < 0x10000 || cp > 0x10FFFF)))
            for (i = 0; i < u8have; i++)
              out[k++] = (char)u8[i];   /* not UTF-8: as it is */
          else
            out[k++] = to_roman(cp);
          u8need = 0;
        }
        continue;
      }
      for (i = 0; i < u8have; i++)  /* cut short: as it is */
        out[k++] = (char)u8[i];
      u8need = 0;
      continue;                     /* c again, with no sequence open */
    }
    p++;
    n--;
    if (c >= 0xC2 && c <= 0xF4) {
      u8[0] = (unsigned char)c;
      u8have = 1;
      u8need = c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    } else {
      out[k++] = (char)c;           /* ASCII, or a byte that cannot start UTF-8 */
    }
  }
  if (k)
    put(out, (size_t)k);
}

/* Puts what an unfinished character holds, as it is. */
static void put_unfinished(void) {
  if (u8need)
    put((const char *)u8, (size_t)u8have);
  u8need = 0;
}

static void update(EventRecord *ev) {
  WindowPtr w = (WindowPtr)ev->message;
  hide_cursor();
  BeginUpdate(w);
  if (w == win)
    draw_all();
  EndUpdate(w);
}

/* What an event is for the console: a character, or one of these. */
enum { NOTHING = -1, STOPPED = -2, ENDED = -3 };

static int quitting;            /* nobody is asked to press a key at the end */

static int take_event(EventRecord *ev) {
  WindowPtr w;
  switch (ev->what) {
  case keyDown:
  case autoKey: {
    char c = (char)(ev->message & charCodeMask);
    if ((ev->modifiers & cmdKey) && c == '.')
      return STOPPED;
    if ((ev->modifiers & cmdKey) && (c == 'd' || c == 'D'))
      return ENDED;
    if (!(ev->modifiers & cmdKey))
      return (unsigned char)c;
    break;
  }
  case updateEvt:
    update(ev);
    break;
  case mouseDown:
    switch (FindWindow(ev->where, &w)) {
    case inSysWindow:
      SystemClick(ev, w);
      break;
    case inDrag:
      DragWindow(w, ev->where, &(**GetGrayRgn()).rgnBBox);
      break;
    case inGoAway:
      if (w == win && TrackGoAway(w, ev->where)) {
        quitting = 1;           /* the user has read enough */
        return ENDED;
      }
      break;
    case inContent:
      if (w == win && state < 0)
        return ENDED;           /* the program has ended */
      SelectWindow(w);
      break;
    }
    break;
  case kHighLevelEvent:         /* the Finder shuts the Mac down, for one */
    if (ev->message == kCoreEventClass && *(long *)&ev->where == kAEQuitApplication) {
      quitting = 1;
      if (state < 0)
        return ENDED;
#if defined(__powerpc__)
      __mac_quit_asked();
#else
      raise(SIGTERM);
#endif
    }
    break;
  }
  return NOTHING;
}

/* Typed while nobody read: read later, as on a terminal. */
static unsigned char ahead[128];
static int nahead;

/* Waits for one key (or the end of input): its character, or -1. */
static int next_key(void) {
  EventRecord ev;
  int c;
  for (;;) {
    /* Also while this waits: when main runs in a task, the main thread takes
       events too (proc.c). */
    if (nahead && state > 0) {
      c = ahead[0];
      BlockMoveData(ahead + 1, ahead, --nahead);
      return c;
    }
#if defined(__powerpc__)
    /* MP mode, while the program runs (a read): a wait of the library like
       any other. On the main thread it serves the tasks (their requests,
       and pool.c's waiters for memory); on a proxy (a task's read) it lets
       the main thread run. Not at the end ("[Finished...]", state -1): the
       tasks stay stopped there, as before (served, a task that then failed
       to allocate ended the program before a key was pressed, fix2 runs
       os9-rvstd-exit-F1, os9-rvstd-panic-F3). Cooperative threads are left
       as they were. */
    if (state > 0)
      blink_cursor();
    if (__mac_mp && state > 0)
      __mac_mp_wait();
    if (__mac_children && state > 0)
      __mac_children();         /* what programs in the background write */
    /* GetNextEvent gives other programs little time: one that a server in
       the background started took 5 s to begin and 5 s to end while this
       window waited for a key in front. */
    if (!WaitNextEvent(everyEvent, &ev, (__mac_mp && state > 0) || __mac_children ? 1 : 10, NULL))
      continue;
#else
    if (state > 0)
      blink_cursor();
    SystemTask();
    if (!GetNextEvent(everyEvent, &ev))
      continue;
#endif
    c = take_event(&ev);
    if (c != NOTHING)
      return c < 0 ? -1 : c;
  }
}

/* Puts a typed character in the line and on the screen. Gives 1 when the
   line is complete. */
static int edit(int c) {
  if (c == '\b') {              /* Delete: the last character, all its bytes */
    if (have) {
      while (have > 1 && (line[have - 1] & 0xC0) == 0x80)
        have--;
      have--;
      put("\b", 1);
    }
    return 0;
  }
  if (c == '\r' || c == '\n') {
    line[have++] = '\n';
    put("\n", 1);
    return 1;
  }
  if (have < (int)sizeof line - 4) {
    char ch = (char)c;          /* MacRoman on the screen, UTF-8 in the line */
    unsigned long u = c < 0x80 ? (unsigned long)c : roman_hi[c - 0x80];
    if (u < 0x80) {
      line[have++] = (char)u;
    } else if (u < 0x800) {
      line[have++] = (char)(0xC0 | u >> 6);
      line[have++] = (char)(0x80 | (u & 0x3F));
    } else {
      line[have++] = (char)(0xE0 | u >> 12);
      line[have++] = (char)(0x80 | (u >> 6 & 0x3F));
      line[have++] = (char)(0x80 | (u & 0x3F));
    }
    put(&ch, 1);
  }
  return 0;
}

#if defined(__powerpc__)
/* __mac_console_idle (proc.h): the window while the program waits for
   another one. */
static int complete;            /* line has all of a line, for a child's read */

static int window_idle(int want) {
  EventRecord ev;
  int c, r = 0;
  if (want && !complete) {
    if (given == have)
      have = given = 0;
    while (nahead && !complete) {
      c = ahead[0];
      BlockMoveData(ahead + 1, ahead, --nahead);
      complete = edit(c);
    }
  }
  if (want && !complete)
    blink_cursor();
  else
    hide_cursor();
  c = WaitNextEvent(everyEvent, &ev, __mac_doze(), NULL);
  __mac_dozed();
  if (c) {
    c = take_event(&ev);
    if (c == STOPPED) {
      nahead = 0;
      if (!complete)
        have = given = 0;
      r = CON_STOP;
    } else if (c == ENDED) {
      eof = complete = want != 0;
    } else if (c >= 0 && want && !complete) {
      complete = edit(c);
    } else if (c >= 0 && nahead < (int)sizeof ahead) {
      ahead[nahead++] = (unsigned char)c;
    }
  }
  return r | (want && complete ? CON_LINE : 0);
}
#endif

void __mac_console_write(const void *buf, size_t n) {
  if (state == 0)
    open_window();
  if (state > 0)
    put_utf8(buf, n);
}

long __mac_console_read(void *buf, size_t n) {
  char *out = buf;
  long k = 0;
  fflush(stdout);               /* show a prompt that has no newline */
  if (state == 0)
    open_window();
  if (state <= 0)
    return 0;
  if (given == have && !eof) {
    have = given = 0;
    put_unfinished();           /* a prompt can end in a MacRoman character */
    for (;;) {
      int c = next_key();
      if (c < 0) {
        hide_cursor();
        eof = 1;
        break;
      }
      if (edit(c))
        break;
    }
  }
#if defined(__powerpc__)
  complete = 0;
#endif
  if (eof && given == have) {   /* once: a later read reads on */
    eof = 0;
    return 0;
  }
  while (given < have && k < (long)n)
    out[k++] = line[given++];
  return k;
}

void __mac_console_close(void) {
  static const char done[] = "\n[Finished: press a key or click]";
  if (state > 0) {
    put_unfinished();
    state = -1;
    eof = 0;
    if (!quitting) {
      put(done, sizeof done - 1);
      next_key();
    }
    DisposeWindow(win);
  }
  state = -1;
}
