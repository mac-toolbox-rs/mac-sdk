/* AltiVec registers keep their values in every thread while others run (mp.c,
   keep_vectors). "vectors off" takes the marks in VRSAVE away first: on a Mac
   with AltiVec the threads then find lost values, which shows that this test
   sees them. Without AltiVec, or without preemptive threads, there is nothing
   to check. The simulators have no AltiVec: run it on a Mac or in QEMU.
   SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <Gestalt.h>

/* Gestalt.h does not name them */
enum { PROCESSOR_FEATURES = 'ppcf', HAS_VECTORS = 4 };
enum { THREADS = 4, SECONDS = 10 };
static int off;
static volatile int stop;

static void *hold(void *arg) {
  unsigned long id = (unsigned long)arg + 1, lost = 0;
  unsigned long in[4] __attribute__((aligned(16))) = { id, id, id, id }, out[4] __attribute__((aligned(16)));
  if (off)
    __asm__ volatile("mtspr 256, %0" : : "r"(0));
  while (!stop) {
    /* v3 and v17 hold the thread's number for a while */
    __asm__ volatile("lvx 3, 0, %0\n\tvor 17, 3, 3\n\tmtctr %2\n1:\tbdnz 1b\n\tvand 3, 3, 17\n\tstvx 3, 0, %1"
                     : : "b"(in), "b"(out), "r"(200000) : "ctr", "memory", "v3", "v17");
    lost += memcmp(in, out, sizeof in) != 0;
  }
  return (void *)lost;
}

int main(int argc, char **argv) {
  pthread_t t[THREADS];
  long features = 0;
  unsigned long i, lost = 0;
  time_t end;
  off = argc > 1 && !strcmp(argv[1], "off");
  if (Gestalt(PROCESSOR_FEATURES, &features) != noErr ||
      !(features & 1L << HAS_VECTORS)) {
    puts("no AltiVec: nothing to check\nall ok");
    return 0;
  }
  for (i = 0; i < THREADS; i++)
    if (pthread_create(&t[i], NULL, hold, (void *)i))
      return puts("FAILED: pthread_create"), 1;
  for (end = time(NULL) + SECONDS; time(NULL) < end;)
    nanosleep(&(struct timespec){ 0, 5000000 }, NULL);
  stop = 1;
  for (i = 0; i < THREADS; i++) {
    void *r;
    pthread_join(t[i], &r);
    lost += (unsigned long)r;
  }
  printf("values lost: %lu\n%s\n", lost, lost ? "FAILED" : "all ok");
  return lost != 0;
}
