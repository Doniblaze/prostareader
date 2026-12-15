/*
 * cpuload.c - demo load generator: N busy threads at a given priority.
 *   cpuload 4 40     -> 4 spinning threads at priority 40 (below acquisition at 50)
 * Shows that scan timing (and QC) holds while the CPU is saturated.
 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void *spin(void *a) { (void)a; volatile unsigned long x = 0; for (;;) x++; return NULL; }

int main(int argc, char **argv) {
    int n    = argc > 1 ? atoi(argv[1]) : 4;
    int prio = argc > 2 ? atoi(argv[2]) : 40;
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_RR);
    struct sched_param sp = { .sched_priority = prio };
    pthread_attr_setschedparam(&at, &sp);
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, &at, spin, NULL); }
    printf("cpuload: %d threads at priority %d (Ctrl-C to stop)\n", n, prio);
    pause();
    return 0;
}
