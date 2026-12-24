/* Checks macfile.h: the type and creator of a file, and a file that is not
 * there. It prints "all ok" at the end, and leaves nothing.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <macfile.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c) ((c) ? (void)0 : (void)(failures++, printf("line %d: %s (errno %d)\n", __LINE__, #c, errno)))

static void *run(void *arg) {
  char info[16], again[16];
  FILE *f = fopen("finfo test", "w");
  (void)arg;
  CHECK(f && fputs("data", f) >= 0 && fclose(f) == 0);
  CHECK(mac_get_finder_info("finfo test", info) == 0 && !memcmp(info, "TEXTttxt", 8));
  memcpy(info, "APPL????", 8);
  CHECK(mac_set_finder_info("finfo test", info) == 0);
  CHECK(mac_get_finder_info("finfo test", again) == 0 && !memcmp(info, again, 16));
  CHECK(unlink("finfo test") == 0);
  CHECK(mac_get_finder_info("finfo test", info) == -1 && errno == ENOENT);
  CHECK(mac_set_finder_info("finfo test", info) == -1 && errno == ENOENT);
  return NULL;
}

int main(void) {
  pthread_t t;
  run(NULL);
  CHECK(pthread_create(&t, NULL, run, NULL) == 0 && pthread_join(t, NULL) == 0);
  if (!failures)
    printf("all ok\n");
  return failures != 0;
}
