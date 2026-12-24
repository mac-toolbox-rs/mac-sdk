/* dlopen, dlsym, dlclose, dlerror and dladdr for the classic Mac OS.
 *
 * On PowerPC a plug-in is a fragment, which the Code Fragment Manager
 * prepares: a PEF container in a file's data fork, which `pef-ld --shared`
 * links. It imports from the system's shared libraries as a program does.
 *
 * A plug-in that calls the C library should use the program's, so that there
 * is one heap, and one set of files and threads. The program is then a
 * library too: `pef-ld --plugin-host tools/link/plugin-host.json` links a
 * program that exports the functions in that file, with a fragment that has
 * the library's name, MacPluginHost. The plug-in is linked with `--imports
 * tools/link/plugin-host.json`. The Code Fragment Manager looks for an import
 * library first among the fragments that the process already has, and so
 * binds the plug-in to the program.
 *
 * The Code Fragment Manager runs on the main thread, also for an MP task.
 *
 * Each dlopen of a plug-in gives a new copy of its data. dlclose removes the
 * plug-in, so nothing of it may be in use: a program whose plug-ins leave
 * thread-specific data destructors behind does not close them.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <Files.h>
#include "macos.h"
#include "mp.h"

/* The handle that dlopen(NULL) gives: the program itself. */
static char program;

/* The reason for the last failure, or NULL. */
static const char *dl_reason;

#if defined(__powerpc__)
#include <CodeFragments.h>

static char dl_text[200];

/* A request to the Code Fragment Manager, which the main thread makes. */
struct request {
  const char *name; /* of the file, or of the symbol */
  CFragConnectionID conn;
  Ptr addr;
  OSErr err;
  Str255 text; /* the fragment that could not be prepared */
};

static void prepare(void *arg) {
  struct request *q = arg;
  Str255 path;
  FSSpec spec;
  Ptr entry;
  q->text[0] = 0;
  if (__mac_path(q->name, path)) {
    q->err = fnfErr;
    return;
  }
  q->err = FSMakeFSSpec(0, 0, path, &spec);
  if (q->err == noErr)
    q->err = GetDiskFragment(&spec, 0, kCFragGoesToEOF, spec.name,
                             kPrivateCFragCopy, &q->conn, &entry, q->text);
}

static void find(void *arg) {
  struct request *q = arg;
  CFragSymbolClass cls;
  size_t n = strlen(q->name);
  if (n > 255) {
    q->err = cfragNoSymbolErr;
    return;
  }
  q->text[0] = (unsigned char)n;
  memcpy(q->text + 1, q->name, n);
  q->err = FindSymbol(q->conn, q->text, &q->addr, &cls);
}

static void close_it(void *arg) {
  struct request *q = arg;
  q->err = CloseConnection(&q->conn);
}
#endif

/* Gives a handle for the program when path is NULL, and else prepares a
   plug-in. */
void *dlopen(const char *path, int mode) {
  (void)mode;
  if (!path)
    return &program;
#if defined(__powerpc__)
  struct request q;
  if (access(path, F_OK)) {
    snprintf(dl_text, sizeof dl_text, "%.80s: no such file", path);
    dl_reason = dl_text;
    return NULL;
  }
  q.name = path;
  __mac_blue_call(prepare, &q);
  if (q.err == noErr)
    return q.conn;
  if (q.text[0])
    snprintf(dl_text, sizeof dl_text, "%.80s: error %d in the fragment %.*s",
             path, q.err, q.text[0] > 63 ? 63 : q.text[0], q.text + 1);
  else
    snprintf(dl_text, sizeof dl_text, "%.80s: error %d", path, q.err);
  dl_reason = dl_text;
#else
  dl_reason = "dlopen loads plug-ins only on PowerPC";
#endif
  return NULL;
}

/* Gives the address of a symbol that a plug-in exports. For a function it is
   that of the descriptor, which is what a C function pointer holds. */
void *dlsym(void *restrict handle, const char *restrict name) {
#if defined(__powerpc__)
  if (handle && handle != &program) {
    struct request q;
    q.name = name;
    q.conn = (CFragConnectionID)handle;
    __mac_blue_call(find, &q);
    if (q.err == noErr)
      return q.addr;
    snprintf(dl_text, sizeof dl_text, "the plug-in does not export %.100s",
             name);
    dl_reason = dl_text;
    return NULL;
  }
#endif
  (void)handle;
  (void)name;
  dl_reason = "the program has no symbol table";
  return NULL;
}

/* Releases a handle. */
int dlclose(void *handle) {
#if defined(__powerpc__)
  if (handle && handle != &program) {
    struct request q;
    q.conn = (CFragConnectionID)handle;
    __mac_blue_call(close_it, &q);
    if (q.err != noErr) {
      snprintf(dl_text, sizeof dl_text, "dlclose: error %d", q.err);
      dl_reason = dl_text;
      return -1;
    }
  }
#endif
  (void)handle;
  return 0;
}

/* Gives the reason for the last failure once, then NULL. */
char *dlerror(void) {
  const char *r = dl_reason;
  dl_reason = NULL;
  return (char *)r;
}

/* Finds no information for an address. */
int dladdr(const void *addr, Dl_info *info) {
  (void)addr;
  (void)info;
  return 0;
}
