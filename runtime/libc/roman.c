/* File names in UTF-8.
 *
 * A program gives and gets file names in UTF-8. The File Manager's calls take
 * MacRoman, and its calls for long names (longname.c) Unicode. This is what
 * path.c, dir.c, longname.c and the console window (window/console.c) convert
 * with. A byte that is no part of a UTF-8 character counts as the MacRoman
 * character that it is, so that names in MacRoman go on working.
 *
 * An HFS Plus volume keeps "e" and an accent where MacRoman has one character.
 * Both forms are taken; names are given in the short one ("precomposed") when
 * MacRoman has the character, and as they are on the disk otherwise.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <string.h>
#include "macos.h"

/* The Unicode characters of MacRoman's 0x80 to 0xFF (Apple's ROMAN.TXT;
   0xDB is the euro sign, as from Mac OS 8.5: older fonts draw the currency
   sign there). One table for both directions. */
const unsigned short __mac_roman_hi[128] = {
  0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
  0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3, 0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
  0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
  0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
  0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB, 0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
  0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
  0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1, 0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
  0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

/* The same characters in two parts: the letter, and which of marks. */
static const char letter[] =
    "AACENOUaaaaaaceeeeiiiinooooouuuu             =                  "
    "           AAO          yY           AEAEEIIIIOO OUUU           ";
static const char mark[] =
    "1234511467152346714671546715467100000000000008000000000000000000"
    "0000000000065500000000001100000000000774164716470647600000000000";
static const unsigned short marks[] = {0, 0x0308, 0x030A, 0x0327, 0x0301, 0x0303, 0x0300, 0x0302, 0x0338};

int __mac_roman_char(unsigned long c) {
  int i;
  if (c < 0x80)
    return (int)c;
  for (i = 0; i < 128; i++)
    if (__mac_roman_hi[i] == c)
      return 0x80 + i;
  return -1;
}

/* The MacRoman character that is the letter b with the mark c, or -1. */
static int with_mark(unsigned long b, unsigned long c) {
  int i;
  if (b >= 0x80 || c < 0x0300 || c > 0x0338)
    return -1;
  for (i = 0; i < 128; i++)
    if (mark[i] != '0' && (unsigned long)letter[i] == b && marks[mark[i] - '0'] == c)
      return 0x80 + i;
  return -1;
}

unsigned __mac_split_mark(unsigned long *c) {
  int r = *c < 0x80 ? 0 : __mac_roman_char(*c);
  if (r < 0x80 || mark[r - 0x80] == '0')
    return 0;
  *c = (unsigned char)letter[r - 0x80];
  return marks[mark[r - 0x80] - '0'];
}

unsigned __mac_utf8_get(const char *s, size_t n, unsigned long *c) {
  static const unsigned long least[] = {0, 0, 0x80, 0x800, 0x10000};
  const unsigned char *p = (const unsigned char *)s;
  unsigned long u = p[0];
  unsigned len = u < 0xC2 ? 1 : u < 0xE0 ? 2 : u < 0xF0 ? 3 : u < 0xF5 ? 4 : 1, i;
  *c = u < 0x80 ? u : __mac_roman_hi[u - 0x80];
  if (len == 1 || len > n)
    return 1;
  u &= 0x7Fu >> len;
  for (i = 1; i < len; i++) {
    if ((p[i] & 0xC0) != 0x80)
      return 1;
    u = u << 6 | (p[i] & 0x3F);
  }
  if (u < least[len] || (u >= 0xD800 && u < 0xE000) || u > 0x10FFFF)
    return 1;
  *c = u;
  return len;
}

unsigned __mac_utf8_put(unsigned long c, char *out) {
  unsigned n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4, i;
  if (n == 1) {
    out[0] = (char)c;
    return 1;
  }
  for (i = n - 1; i; i--, c >>= 6)
    out[i] = (char)(0x80 | (c & 0x3F));
  out[0] = (char)(0xF00u >> n | c);
  return n;
}

int __mac_to_roman(const char *s, size_t len, unsigned char *out, unsigned size) {
  unsigned n = 0;
  unsigned long last = 0x80;    /* the letter before, for a mark; 0x80: none */
  while (len) {
    unsigned long c;
    unsigned k = __mac_utf8_get(s, len, &c);
    int r = with_mark(last, c);
    if (r >= 0)
      n--;
    else if ((r = __mac_roman_char(c)) < 0)
      return -1;
    if (n < size)
      out[n] = (unsigned char)r;
    n++;
    last = c;
    s += k;
    len -= k;
  }
  return (int)n;
}

void __mac_name_add(struct __mac_name *o, unsigned long c) {
  char u[4];
  unsigned k;
  int r = with_mark(o->last, c);
  if (r >= 0) {
    c = __mac_roman_hi[r - 0x80];
    o->n--;                     /* the letter: one byte */
  }
  k = __mac_utf8_put(c, u);
  if (o->n + k < o->size)
    memcpy(o->out + o->n, u, k);
  o->n += k;
  o->last = c;
}

size_t __mac_name_end(struct __mac_name *o) {
  if (o->n < o->size)
    o->out[o->n] = 0;
  return o->n;
}

size_t __mac_posix_name(const unsigned char *name, char *out, size_t size) {
  struct __mac_name o = {out, size, 0, 0x80};
  unsigned i;
  for (i = 1; i <= name[0]; i++) {
    unsigned char c = name[i];
    __mac_name_add(&o, c == '/' ? ':' : c < 0x80 ? c : __mac_roman_hi[c - 0x80]);
  }
  return __mac_name_end(&o);
}

size_t __mac_utf8_name(const char *s, size_t len, char *out, size_t size) {
  struct __mac_name o = {out, size, 0, 0x80};
  while (len) {
    unsigned long c;
    unsigned k = __mac_utf8_get(s, len, &c);
    __mac_name_add(&o, c);
    s += k;
    len -= k;
  }
  return __mac_name_end(&o);
}
