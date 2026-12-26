// baldur_cpu_bench.c — Multi-thread ARM64 FP64/NEON CPU stress + throughput bench
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static volatile int g_stop = 0;

typedef struct {
    int id;
    double ops;
} WorkerArg;

static void *worker(void *p) {
    WorkerArg *a = (WorkerArg *)p;
    double x0 = 1.000001 + a->id * 0.001, x1 = 1.000002, x2 = 1.000003, x3 = 1.000004;
    double c = 0.9999991, d = 1.0000003;
    uint64_t iters = 0;
    while (!g_stop) {
        for (int i = 0; i < 4096; i++) {
            x0 = x0 * c + d; x1 = x1 * c + d; x2 = x2 * c + d; x3 = x3 * c + d;
            x0 = x0 * d - c; x1 = x1 * d - c; x2 = x2 * d - c; x3 = x3 * d - c;
        }
        iters++;
    }
    volatile double sink = x0 + x1 + x2 + x3;
    (void)sink;
    // 4096 * 8 FMAs = 65536 FLOPs per iter
    a->ops = (double)iters * 65536.0;
    return NULL;
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    int nthreads = (argc > 1) ? atoi(argv[1]) : 1;
    int secs     = (argc > 2) ? atoi(argv[2]) : 10;
    if (nthreads < 1) nthreads = 1;
    if (nthreads > 16) nthreads = 16;
    if (secs < 1) secs = 1;

    pthread_t th[16];
    WorkerArg args[16];
    double t0 = now_sec();
    for (int i = 0; i < nthreads; i++) {
        args[i].id = i;
        args[i].ops = 0;
        pthread_create(&th[i], NULL, worker, &args[i]);
    }
    struct timespec slp = { secs, 0 };
    nanosleep(&slp, NULL);
    g_stop = 1;
    double total = 0;
    for (int i = 0; i < nthreads; i++) {
        pthread_join(th[i], NULL);
        total += args[i].ops;
    }
    double dt = now_sec() - t0;
    printf("CPU_BENCH threads=%d secs=%.2f gflops=%.2f\n", nthreads, dt, total / dt / 1e9);
    return 0;
}
