/*
 * guardian.c - minimal supervisor: starts each program given on the command
 * line and restarts it if it dies.  (In production you would use the QNX
 * High Availability Manager, `ham`; this keeps the demo self-contained.)
 *
 *   guardian ./pstat ./reader
 */
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

#define MAXP 8
static char  *g_prog[MAXP];
static pid_t  g_pid[MAXP];
static int    g_restarts[MAXP];
static double g_respawn_ms[MAXP];

static pid_t start(int i) {
    char rbuf[16], mbuf[24];
    snprintf(rbuf, sizeof rbuf, "%d", g_restarts[i]);
    snprintf(mbuf, sizeof mbuf, "%.2f", g_respawn_ms[i]);
    setenv("PR_RESTARTS", rbuf, 1);
    setenv("PR_RESPAWN_MS", mbuf, 1);
    char *argv[] = { g_prog[i], NULL };
    pid_t pid;
    if (posix_spawn(&pid, g_prog[i], NULL, NULL, argv, environ) != 0) {
        perror("guardian: posix_spawn");
        return -1;
    }
    printf("guardian: started %s (pid %d, restarts %d)\n", g_prog[i], pid, g_restarts[i]);
    return pid;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    int n = argc - 1;
    if (n < 1 || n > MAXP) { fprintf(stderr, "usage: guardian prog [prog...]\n"); return 1; }
    for (int i = 0; i < n; i++) {
        g_prog[i] = argv[i + 1];
        g_pid[i]  = start(i);
        usleep(200000);                      /* let the driver register first */
    }
    for (;;) {
        int st;
        pid_t dead = wait(&st);
        if (dead < 0) { sleep(1); continue; }
        for (int i = 0; i < n; i++) {
            if (g_pid[i] != dead) continue;
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            fprintf(stderr, "guardian: %s (pid %d) died (%s %d) - restarting\n", g_prog[i], dead,
                    WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
            g_restarts[i]++;
            /* Spawn first, then record monotonic respawn latency */
            g_pid[i] = start(i);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            g_respawn_ms[i] = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
            FILE *rf = fopen("/tmp/pr_respawn.txt", "w");
            if (rf) { fprintf(rf, "%.2f\n", g_respawn_ms[i]); fclose(rf); }
            printf("guardian: respawn of %s (new pid %d) took %.2f ms\n",
                   g_prog[i], g_pid[i], g_respawn_ms[i]);
        }
    }
}
