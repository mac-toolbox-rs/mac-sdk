/* The alert a program that declared its memory sizes (macmem.h) shows when
 * its partition cannot hold them (pool.c's plan), before main runs; the
 * program then quits. It needs no resources: the dialog's item list is built
 * in memory (one OK button and one static text), so that nothing collides
 * with the program's own resources and it works on System 3, where a
 * program gets all of memory and the Finder's Get Info has no memory size.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <string.h>
#include <Dialogs.h>
#include <Events.h>
#include <Fonts.h>
#include <Gestalt.h>
#include <Menus.h>
#include <OSUtils.h>
#include <Quickdraw.h>
#include <SegLoad.h>
#include <TextEdit.h>
#include <Windows.h>
#include "macos.h"

#pragma clang diagnostic ignored "-Wuser-defined-warnings"

static QDGlobals alert_qd;
static const unsigned char empty_title[1] = {0};

#define TEMP_BITS ((1L << 4) | (1L << 5) | (1L << 6))
#define WIDTH 380
#define HEIGHT 130

static char *add(char *p, const char *s) {
  while (*s)
    *p++ = *s++;
  return p;
}

static char *add_number(char *p, unsigned long n) {
  char buf[12];
  int i = sizeof buf;
  do
    buf[--i] = (char)('0' + n % 10);
  while ((n /= 10) && i);
  while (i < (int)sizeof buf)
    *p++ = buf[i++];
  return p;
}

static unsigned char *put16(unsigned char *p, int v) {
  p[0] = (unsigned char)(v >> 8);
  p[1] = (unsigned char)v;
  return p + 2;
}

/* One item of a dialog item list. */
static unsigned char *item(unsigned char *p, int top, int left, int bottom, int right, int type,
                           const char *text, int len) {
  memset(p, 0, 4);
  p += 4;
  p = put16(p, top);
  p = put16(p, left);
  p = put16(p, bottom);
  p = put16(p, right);
  *p++ = (unsigned char)type;
  *p++ = (unsigned char)len;
  memcpy(p, text, (size_t)len);
  p += len;
  if (len & 1)
    *p++ = 0;
  return p;
}

/* need_kb: the partition the program needs (the linker's minimum size, or
   the plan's estimate); short_kb: how much more than there is. */
void __mac_mem_alert(unsigned long need_kb, unsigned long short_kb) {
  static unsigned char list[400];
  char text[256], *t = text;
  const unsigned char *app = LMGetCurApName();
  unsigned char *p = list;
  long attr;
  int has_partitions, n;
  Handle items = NULL;
  Rect box, screen;
  DialogPtr d;
  short hit = 0;
  has_partitions = __mac_gestalt(gestaltOSAttr, &attr) == noErr && (attr & TEMP_BITS) == TEMP_BITS;
  n = app[0] > 31 ? 31 : app[0];
  memcpy(t, app + 1, (size_t)n);
  t += n;
  if (has_partitions) {
    t = add(t, " needs at least ");
    t = add_number(t, need_kb);
    t = add(t, " K of memory. Select its icon in the Finder, choose Get Info, "
               "and set its memory size to at least ");
    t = add_number(t, need_kb);
    t = add(t, " K.");
  } else {
    t = add(t, " needs ");
    t = add_number(t, short_kb ? short_kb : 1);
    t = add(t, " K more memory than this Macintosh has free.");
  }
  /* a host on the serial port (hostcon.c) gets the text too */
  if (__mac_host_write(2, text, (size_t)(t - text)))
    __mac_host_write(2, "\n", 1);
  InitGraf(&alert_qd.thePort);
  InitFonts();
  FlushEvents(everyEvent, 0);
  InitWindows();
  InitMenus();
  TEInit();
  InitDialogs(NULL);
  InitCursor();
  screen = alert_qd.screenBits.bounds;
  p = put16(p, 1); /* two items */
  p = item(p, HEIGHT - 36, WIDTH - 86, HEIGHT - 16, WIDTH - 16, 4 /* button */, "OK", 2);
  p = item(p, 14, 16, HEIGHT - 44, WIDTH - 16, 8 | 128 /* static text, disabled */, text,
           (int)(t - text));
  if (PtrToHand(list, &items, (long)(p - list)) != noErr || !items)
    return;
  SetRect(&box, 0, 0, WIDTH, HEIGHT);
  OffsetRect(&box, (short)(screen.left + (screen.right - screen.left - WIDTH) / 2),
             (short)(screen.top + (screen.bottom - screen.top - HEIGHT) / 3));
  d = NewDialog(NULL, &box, empty_title, true, dBoxProc, (WindowPtr)-1, false, 0, items);
  if (!d)
    return;
  SysBeep(10);
  while (hit != 1)
    ModalDialog(NULL, &hit);
  DisposeDialog(d);
}
