/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * baldur-membench: Portable C11 Memory Bandwidth (STREAM), Random Pointer-Chasing Latency
 * (Sattolo 64 B cache-line cycle), and P/E Core + QoS Wakeup Jitter Benchmark for
 * Lenovo Legion Tab Y700 5th Gen (TB-323FU / SM8850 "baldur").
 *
 * Builds cleanly on:
 *   Linux:  gcc   -std=c11 -O2 -Wall -Wextra -Wshadow -Werror -pthread baldur_membench.c -o baldur-membench
 *   macOS:  clang -std=c11 -O2 -Wall -Wextra -Wshadow -Werror -pthread baldur_membench.c -o baldur-membench
 *
 * Usage:
 *   baldur-membench [--quick] [--json] [--threads N] [--duration-ms MS] [--help]
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach_time.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

#define MB_CACHELINE_BYTES 64u
#define MB_STRIDE_U64 (MB_CACHELINE_BYTES / sizeof(uint64_t))
#define MB_MAX_THREADS 16u
#define MB_SCHEMA_VERSION "baldur-membench/1"

/* Volatile sink preventing dead-code elimination of read / chase loops. */
static volatile uint64_t g_mb_sink = 0;

/* =========================================================================
 * Portable Monotonic Nanosecond Clock & Thread Helpers
 * ========================================================================= */
static uint64_t mb_now_ns(void)
{
#ifdef __APPLE__
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0u) {
        mach_timebase_info(&tb);
    }
    const uint64_t raw = mach_absolute_time();
    /* Avoid 64-bit overflow when multiplying raw * numer. */
    const uint64_t q = raw / tb.denom;
    const uint64_t r = raw % tb.denom;
    return q * tb.numer + (r * tb.numer) / tb.denom;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static void mb_sleep_us(uint32_t us)
{
    struct timespec req;
    req.tv_sec = (time_t)(us / 1000000u);
    req.tv_nsec = (long)((us % 1000000u) * 1000u);
    nanosleep(&req, NULL);
}

static uint32_t mb_detect_cpus(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) return 1u;
    if (n > (long)MB_MAX_THREADS) return MB_MAX_THREADS;
    return (uint32_t)n;
}

static void mb_set_thread_qos(bool interactive)
{
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(
        interactive ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_BACKGROUND, 0);
#else
    (void)interactive;
#endif
}

static void *mb_alloc_aligned(size_t bytes)
{
    void *ptr = NULL;
    const size_t sz = bytes < MB_CACHELINE_BYTES ? MB_CACHELINE_BYTES : bytes;
    if (posix_memalign(&ptr, MB_CACHELINE_BYTES, sz) != 0) return NULL;
    return ptr;
}

/* Portable reusable barrier (macOS lacks pthread_barrier_t). */
typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    uint32_t needed;
    uint32_t waiting;
    uint32_t gen;
} mb_barrier_t;

static int mb_barrier_init(mb_barrier_t *b, uint32_t count)
{
    if (!b || count == 0u) return -1;
    if (pthread_mutex_init(&b->mtx, NULL) != 0) return -1;
    if (pthread_cond_init(&b->cv, NULL) != 0) {
        pthread_mutex_destroy(&b->mtx);
        return -1;
    }
    b->needed = count;
    b->waiting = 0u;
    b->gen = 0u;
    return 0;
}

static void mb_barrier_destroy(mb_barrier_t *b)
{
    pthread_cond_destroy(&b->cv);
    pthread_mutex_destroy(&b->mtx);
}

static void mb_barrier_wait(mb_barrier_t *b)
{
    pthread_mutex_lock(&b->mtx);
    const uint32_t my_gen = b->gen;
    if (++b->waiting >= b->needed) {
        b->waiting = 0u;
        ++b->gen;
        pthread_cond_broadcast(&b->cv);
    } else {
        while (b->gen == my_gen) {
            pthread_cond_wait(&b->cv, &b->mtx);
        }
    }
    pthread_mutex_unlock(&b->mtx);
}

/* =========================================================================
 * Pure Core Math: Bandwidth, Sattolo Cycle Permutation, Percentiles
 * ========================================================================= */
static inline uint64_t mb_xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

/* Build a single Hamiltonian cycle across `node_count` cache lines (stride = 64 B) using Sattolo's algorithm.
 * Each entry at `buf[i * MB_STRIDE_U64]` stores the next node index (0..node_count-1). */
static bool mb_build_sattolo_cycle(uint64_t *buf, size_t node_count, uint64_t seed)
{
    if (!buf || node_count == 0u) return false;
    for (size_t i = 0; i < node_count; ++i) {
        buf[i * MB_STRIDE_U64] = (uint64_t)i;
    }
    if (node_count == 1u) return true;
    uint64_t rng = seed ? seed : 0x9e3779b97f4a7c15ULL;
    for (size_t i = node_count - 1u; i > 0u; --i) {
        const size_t j = (size_t)(mb_xorshift64(&rng) % i);
        const uint64_t tmp = buf[i * MB_STRIDE_U64];
        buf[i * MB_STRIDE_U64] = buf[j * MB_STRIDE_U64];
        buf[j * MB_STRIDE_U64] = tmp;
    }
    return true;
}

/* Verify that `buf` forms a single full-coverage cycle visiting all `node_count` nodes exactly once. */
static bool mb_verify_sattolo_cycle(const uint64_t *buf, size_t node_count)
{
    if (!buf || node_count == 0u) return false;
    uint8_t *seen = (uint8_t *)calloc(node_count, 1u);
    if (!seen) return false;
    uint64_t cur = 0u;
    size_t visited = 0u;
    bool ok = true;
    for (size_t step = 0; step < node_count; ++step) {
        if (cur >= node_count || seen[cur]) {
            ok = false;
            break;
        }
        seen[cur] = 1u;
        ++visited;
        cur = buf[cur * MB_STRIDE_U64];
    }
    free(seen);
    return ok && visited == node_count && cur == 0u;
}

/* Decimal GB/s (10^9 bytes/sec) from bytes moved and elapsed nanoseconds. */
static double mb_calc_bw_gbs(double total_bytes, uint64_t elapsed_ns)
{
    if (elapsed_ns == 0u || total_bytes <= 0.0) return 0.0;
    return total_bytes / (double)elapsed_ns;
}

static int mb_cmp_double(const void *a, const void *b)
{
    const double da = *(const double *)a;
    const double db = *(const double *)b;
    return (da < db) ? -1 : (da > db) ? 1 : 0;
}

/* Nearest-rank percentile on a sorted ascending array of `n` values (`pct` in 0..100). */
static double mb_calc_percentile(const double *sorted, size_t n, double pct)
{
    if (!sorted || n == 0u) return 0.0;
    if (pct <= 0.0) return sorted[0];
    if (pct >= 100.0) return sorted[n - 1u];
    const double rank = (pct / 100.0) * (double)n;
    size_t idx = (size_t)rank;
    if (rank > (double)idx) ++idx;
    if (idx == 0u) idx = 1u;
    if (idx > n) idx = n;
    return sorted[idx - 1u];
}

/* =========================================================================
 * 1. Sequential Bandwidth (STREAM-style Read / Write / Copy / Triad)
 * ========================================================================= */
typedef enum {
    MB_OP_READ = 0,
    MB_OP_WRITE = 1,
    MB_OP_COPY = 2,
    MB_OP_TRIAD = 3,
} mb_stream_op_t;

typedef struct {
    mb_barrier_t *barrier;
    uint64_t *a;
    uint64_t *b;
    uint64_t *c;
    size_t elems;
    mb_stream_op_t op;
    uint64_t duration_ns;
    double bytes_moved;
    uint64_t elapsed_ns;
    uint64_t acc_sink;
} mb_stream_worker_t;

static double mb_stream_op_bytes_factor(mb_stream_op_t op)
{
    switch (op) {
        case MB_OP_READ:  return 1.0;
        case MB_OP_WRITE: return 1.0;
        case MB_OP_COPY:  return 2.0;
        case MB_OP_TRIAD: return 3.0;
    }
    return 1.0;
}

static void mb_stream_run_once(mb_stream_op_t op, uint64_t *a, uint64_t *b, uint64_t *c,
                               size_t elems, uint64_t *sink_out)
{
    const size_t n8 = elems & ~(size_t)7u;
    if (op == MB_OP_READ) {
        uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        for (size_t i = 0; i < n8; i += 8u) {
            s0 += a[i + 0u] ^ a[i + 4u];
            s1 += a[i + 1u] ^ a[i + 5u];
            s2 += a[i + 2u] ^ a[i + 6u];
            s3 += a[i + 3u] ^ a[i + 7u];
        }
        *sink_out ^= (s0 + s1 + s2 + s3);
    } else if (op == MB_OP_WRITE) {
        const uint64_t pat = 0x5a5a5a5a5a5a5a5aULL ^ (*sink_out & 0xffu);
        for (size_t i = 0; i < n8; i += 8u) {
            a[i + 0u] = pat;
            a[i + 1u] = pat;
            a[i + 2u] = pat;
            a[i + 3u] = pat;
            a[i + 4u] = pat;
            a[i + 5u] = pat;
            a[i + 6u] = pat;
            a[i + 7u] = pat;
        }
    } else if (op == MB_OP_COPY) {
        for (size_t i = 0; i < n8; i += 8u) {
            a[i + 0u] = b[i + 0u];
            a[i + 1u] = b[i + 1u];
            a[i + 2u] = b[i + 2u];
            a[i + 3u] = b[i + 3u];
            a[i + 4u] = b[i + 4u];
            a[i + 5u] = b[i + 5u];
            a[i + 6u] = b[i + 6u];
            a[i + 7u] = b[i + 7u];
        }
    } else {
        const uint64_t k = 3ULL;
        for (size_t i = 0; i < n8; i += 8u) {
            a[i + 0u] = b[i + 0u] + k * c[i + 0u];
            a[i + 1u] = b[i + 1u] + k * c[i + 1u];
            a[i + 2u] = b[i + 2u] + k * c[i + 2u];
            a[i + 3u] = b[i + 3u] + k * c[i + 3u];
            a[i + 4u] = b[i + 4u] + k * c[i + 4u];
            a[i + 5u] = b[i + 5u] + k * c[i + 5u];
            a[i + 6u] = b[i + 6u] + k * c[i + 6u];
            a[i + 7u] = b[i + 7u] + k * c[i + 7u];
        }
    }
}

static void *mb_stream_worker_main(void *arg)
{
    mb_stream_worker_t *w = (mb_stream_worker_t *)arg;
    mb_set_thread_qos(true);
    uint64_t local_sink = 0;

    /* Touch and warm buffers before synchronized start. */
    mb_stream_run_once(MB_OP_WRITE, w->a, w->b, w->c, w->elems, &local_sink);
    if (w->b) mb_stream_run_once(MB_OP_WRITE, w->b, w->a, w->c, w->elems, &local_sink);
    if (w->c) mb_stream_run_once(MB_OP_WRITE, w->c, w->a, w->b, w->elems, &local_sink);

    mb_barrier_wait(w->barrier);
    const uint64_t t0 = mb_now_ns();
    uint64_t now = t0;
    uint64_t passes = 0;
    do {
        mb_stream_run_once(w->op, w->a, w->b, w->c, w->elems, &local_sink);
        ++passes;
        now = mb_now_ns();
    } while ((now - t0) < w->duration_ns);
    const uint64_t elapsed = (now > t0) ? (now - t0) : 1u;

    w->elapsed_ns = elapsed;
    w->bytes_moved = (double)passes * (double)(w->elems * sizeof(uint64_t)) * mb_stream_op_bytes_factor(w->op);
    w->acc_sink = local_sink ^ w->a[0];
    return NULL;
}

typedef struct {
    size_t working_set_bytes;
    const char *tier_label;
    uint32_t threads;
    double read_gbs;
    double write_gbs;
    double copy_gbs;
    double triad_gbs;
} mb_bw_row_t;

static double mb_measure_stream_op(size_t ws_bytes, uint32_t threads, mb_stream_op_t op, uint32_t duration_ms)
{
    if (threads == 0u) threads = 1u;
    if (threads > MB_MAX_THREADS) threads = MB_MAX_THREADS;
    /* Split working set evenly across threads (rounded to 64 B), minimum 8 KiB per thread. */
    size_t per_thr_bytes = ws_bytes / threads;
    if (per_thr_bytes < 8192u) per_thr_bytes = 8192u;
    per_thr_bytes &= ~(size_t)(MB_CACHELINE_BYTES - 1u);
    const size_t elems = per_thr_bytes / sizeof(uint64_t);

    mb_barrier_t barrier;
    if (mb_barrier_init(&barrier, threads) != 0) return 0.0;

    mb_stream_worker_t workers[MB_MAX_THREADS];
    pthread_t tids[MB_MAX_THREADS];
    memset(workers, 0, sizeof(workers));

    bool alloc_ok = true;
    for (uint32_t i = 0; i < threads; ++i) {
        workers[i].barrier = &barrier;
        workers[i].elems = elems;
        workers[i].op = op;
        workers[i].duration_ns = (uint64_t)duration_ms * 1000000ULL;
        workers[i].a = (uint64_t *)mb_alloc_aligned(per_thr_bytes);
        if (op == MB_OP_COPY || op == MB_OP_TRIAD) {
            workers[i].b = (uint64_t *)mb_alloc_aligned(per_thr_bytes);
        }
        if (op == MB_OP_TRIAD) {
            workers[i].c = (uint64_t *)mb_alloc_aligned(per_thr_bytes);
        }
        if (!workers[i].a || ((op == MB_OP_COPY || op == MB_OP_TRIAD) && !workers[i].b) ||
            (op == MB_OP_TRIAD && !workers[i].c)) {
            alloc_ok = false;
            break;
        }
    }

    double sum_gbs = 0.0;
    if (alloc_ok) {
        if (threads == 1u) {
            mb_stream_worker_main(&workers[0]);
        } else {
            uint32_t spawned = 0;
            for (uint32_t i = 0; i < threads; ++i) {
                if (pthread_create(&tids[i], NULL, mb_stream_worker_main, &workers[i]) != 0) break;
                ++spawned;
            }
            if (spawned == threads) {
                for (uint32_t i = 0; i < threads; ++i) pthread_join(tids[i], NULL);
            } else {
                /* Unblock any already-spawned threads cleanly on unexpected thread creation failure. */
                for (uint32_t i = 0; i < spawned; ++i) pthread_cancel(tids[i]);
                for (uint32_t i = 0; i < spawned; ++i) pthread_join(tids[i], NULL);
                alloc_ok = false;
            }
        }
        if (alloc_ok) {
            uint64_t sink_mix = 0;
            for (uint32_t i = 0; i < threads; ++i) {
                sum_gbs += mb_calc_bw_gbs(workers[i].bytes_moved, workers[i].elapsed_ns);
                sink_mix ^= workers[i].acc_sink;
            }
            g_mb_sink ^= sink_mix;
        }
    }

    for (uint32_t i = 0; i < threads; ++i) {
        free(workers[i].a);
        free(workers[i].b);
        free(workers[i].c);
    }
    mb_barrier_destroy(&barrier);
    return sum_gbs;
}

/* =========================================================================
 * 2. Random Pointer-Chasing Latency (Sattolo 64 B Cache-Line Stride)
 * ========================================================================= */
typedef struct {
    size_t working_set_bytes;
    const char *tier_label;
    double ns_per_access;
    uint64_t accesses;
} mb_lat_row_t;

static double mb_measure_latency_ns(uint64_t *buf, size_t bytes, uint32_t duration_ms, uint64_t *accesses_out)
{
    const size_t nodes = bytes / MB_CACHELINE_BYTES;
    if (!buf || nodes == 0u) return 0.0;
    if (!mb_build_sattolo_cycle(buf, nodes, 0x243f6a8885a308d3ULL ^ (uint64_t)bytes)) return 0.0;
    if (nodes <= 256u && !mb_verify_sattolo_cycle(buf, nodes)) return 0.0;

    /* Warmup traversal to fault pages and establish cache hierarchy residency. */
    uint64_t idx = 0u;
    const size_t warmup = nodes < 65536u ? nodes : 65536u;
    for (size_t i = 0; i < warmup; ++i) {
        idx = buf[idx * MB_STRIDE_U64];
    }

    const uint64_t dur_ns = (uint64_t)duration_ms * 1000000ULL;
    const uint64_t t0 = mb_now_ns();
    uint64_t now = t0;
    uint64_t total_steps = 0u;
    const uint32_t batch = (bytes >= (16u << 20)) ? 16384u : 65536u;
    do {
        for (uint32_t k = 0; k < batch; k += 8u) {
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
            idx = buf[idx * MB_STRIDE_U64];
        }
        total_steps += batch;
        now = mb_now_ns();
    } while ((now - t0) < dur_ns);

    g_mb_sink ^= idx;
    if (accesses_out) *accesses_out = total_steps;
    const uint64_t elapsed = (now > t0) ? (now - t0) : 1u;
    return (double)elapsed / (double)total_steps;
}

/* =========================================================================
 * 3. P/E Core & QoS Wakeup Jitter Probe + Multi-Thread Scaling
 * ========================================================================= */
typedef struct {
    double p50_us;
    double p95_us;
    double p99_us;
    double max_us;
    uint32_t samples;
} mb_jitter_stats_t;

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t cv_go;
    pthread_cond_t cv_done;
    bool interactive;
    bool stop;
    uint64_t seq;
    uint64_t seen;
    uint64_t signal_ns;
    uint64_t wake_ns;
} mb_wake_ctx_t;

static void *mb_wake_responder(void *arg)
{
    mb_wake_ctx_t *ctx = (mb_wake_ctx_t *)arg;
    mb_set_thread_qos(ctx->interactive);
    pthread_mutex_lock(&ctx->mtx);
    for (;;) {
        while (!ctx->stop && ctx->seen == ctx->seq) {
            pthread_cond_wait(&ctx->cv_go, &ctx->mtx);
        }
        if (ctx->stop) break;
        ctx->wake_ns = mb_now_ns();
        ctx->seen = ctx->seq;
        pthread_cond_signal(&ctx->cv_done);
    }
    pthread_mutex_unlock(&ctx->mtx);
    return NULL;
}

static mb_jitter_stats_t mb_measure_wakeup_jitter(bool interactive, uint32_t sample_count)
{
    mb_jitter_stats_t st;
    memset(&st, 0, sizeof(st));
    if (sample_count == 0u) return st;

    double *lat_us = (double *)calloc(sample_count, sizeof(double));
    if (!lat_us) return st;

    mb_wake_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.interactive = interactive;
    pthread_mutex_init(&ctx.mtx, NULL);
    pthread_cond_init(&ctx.cv_go, NULL);
    pthread_cond_init(&ctx.cv_done, NULL);

    pthread_t tid;
    if (pthread_create(&tid, NULL, mb_wake_responder, &ctx) == 0) {
        for (uint32_t i = 0; i < sample_count; ++i) {
            mb_sleep_us(200u);
            pthread_mutex_lock(&ctx.mtx);
            ctx.signal_ns = mb_now_ns();
            ++ctx.seq;
            pthread_cond_signal(&ctx.cv_go);
            while (ctx.seen != ctx.seq) {
                pthread_cond_wait(&ctx.cv_done, &ctx.mtx);
            }
            const uint64_t dt = (ctx.wake_ns >= ctx.signal_ns) ? (ctx.wake_ns - ctx.signal_ns) : 0u;
            pthread_mutex_unlock(&ctx.mtx);
            lat_us[i] = (double)dt / 1000.0;
        }
        pthread_mutex_lock(&ctx.mtx);
        ctx.stop = true;
        pthread_cond_signal(&ctx.cv_go);
        pthread_mutex_unlock(&ctx.mtx);
        pthread_join(tid, NULL);

        qsort(lat_us, sample_count, sizeof(double), mb_cmp_double);
        st.p50_us = mb_calc_percentile(lat_us, sample_count, 50.0);
        st.p95_us = mb_calc_percentile(lat_us, sample_count, 95.0);
        st.p99_us = mb_calc_percentile(lat_us, sample_count, 99.0);
        st.max_us = lat_us[sample_count - 1u];
        st.samples = sample_count;
    }

    pthread_cond_destroy(&ctx.cv_done);
    pthread_cond_destroy(&ctx.cv_go);
    pthread_mutex_destroy(&ctx.mtx);
    free(lat_us);
    return st;
}

typedef struct {
    mb_barrier_t *barrier;
    uint64_t duration_ns;
    uint64_t ops_done;
    uint64_t elapsed_ns;
    uint64_t seed;
} mb_scale_worker_t;

static void *mb_scale_worker_main(void *arg)
{
    mb_scale_worker_t *w = (mb_scale_worker_t *)arg;
    mb_set_thread_qos(true);
    mb_barrier_wait(w->barrier);
    const uint64_t t0 = mb_now_ns();
    uint64_t now = t0;
    uint64_t x = w->seed ? w->seed : 0x123456789abcdef0ULL;
    uint64_t y = x ^ 0xfedcba9876543210ULL;
    uint64_t ops = 0u;
    do {
        for (uint32_t i = 0; i < 4096u; ++i) {
            x = (x * 6364136223846793005ULL) + 1442695040888963407ULL;
            y ^= (x >> 17) + (y << 9);
        }
        ops += 4096u;
        now = mb_now_ns();
    } while ((now - t0) < w->duration_ns);
    w->ops_done = ops;
    w->elapsed_ns = (now > t0) ? (now - t0) : 1u;
    g_mb_sink ^= (x ^ y);
    return NULL;
}

typedef struct {
    uint32_t threads;
    double mops_per_sec;
    double speedup;
} mb_scale_row_t;

static double mb_measure_compute_mops(uint32_t threads, uint32_t duration_ms)
{
    if (threads == 0u) threads = 1u;
    if (threads > MB_MAX_THREADS) threads = MB_MAX_THREADS;
    mb_barrier_t barrier;
    if (mb_barrier_init(&barrier, threads) != 0) return 0.0;

    mb_scale_worker_t workers[MB_MAX_THREADS];
    pthread_t tids[MB_MAX_THREADS];
    memset(workers, 0, sizeof(workers));
    for (uint32_t i = 0; i < threads; ++i) {
        workers[i].barrier = &barrier;
        workers[i].duration_ns = (uint64_t)duration_ms * 1000000ULL;
        workers[i].seed = 0x9e3779b97f4a7c15ULL * (uint64_t)(i + 1u);
    }

    if (threads == 1u) {
        mb_scale_worker_main(&workers[0]);
    } else {
        for (uint32_t i = 0; i < threads; ++i) {
            if (pthread_create(&tids[i], NULL, mb_scale_worker_main, &workers[i]) != 0) {
                for (uint32_t j = 0; j < i; ++j) pthread_cancel(tids[j]);
                for (uint32_t j = 0; j < i; ++j) pthread_join(tids[j], NULL);
                mb_barrier_destroy(&barrier);
                return 0.0;
            }
        }
        for (uint32_t i = 0; i < threads; ++i) pthread_join(tids[i], NULL);
    }

    double total_mops = 0.0;
    for (uint32_t i = 0; i < threads; ++i) {
        total_mops += ((double)workers[i].ops_done * 1000.0) / (double)workers[i].elapsed_ns;
    }
    mb_barrier_destroy(&barrier);
    return total_mops;
}

/* =========================================================================
 * Output Formatting (Table + Strict JSON)
 * ========================================================================= */
typedef struct {
    bool quick;
    bool json_out;
    uint32_t max_threads;
    uint32_t duration_ms;
} mb_cli_opts_t;

static void mb_print_json(const mb_cli_opts_t *opts, uint32_t online_cpus,
                          const mb_bw_row_t *bw_rows, size_t bw_count,
                          const mb_lat_row_t *lat_rows, size_t lat_count,
                          const mb_jitter_stats_t *jit_inter,
                          const mb_jitter_stats_t *jit_bg,
                          const mb_scale_row_t *scale_rows, size_t scale_count)
{
#ifdef __APPLE__
    const char *os_name = "darwin";
#else
    const char *os_name = "linux";
#endif
#if defined(__aarch64__) || defined(__arm64__)
    const char *arch_name = "arm64";
#elif defined(__x86_64__)
    const char *arch_name = "x86_64";
#else
    const char *arch_name = "unknown";
#endif

    printf("{\n");
    printf("  \"schema\": \"%s\",\n", MB_SCHEMA_VERSION);
    printf("  \"platform\": {\"os\": \"%s\", \"arch\": \"%s\", \"online_cpus\": %u, \"max_threads\": %u, \"quick\": %s, \"duration_ms\": %u},\n",
           os_name, arch_name, online_cpus, opts->max_threads, opts->quick ? "true" : "false", opts->duration_ms);

    printf("  \"bandwidth_gbs\": [\n");
    for (size_t i = 0; i < bw_count; ++i) {
        printf("    {\"tier\": \"%s\", \"bytes\": %zu, \"threads\": %u, \"read\": %.3f, \"write\": %.3f, \"copy\": %.3f, \"triad\": %.3f}%s\n",
               bw_rows[i].tier_label, bw_rows[i].working_set_bytes, bw_rows[i].threads,
               bw_rows[i].read_gbs, bw_rows[i].write_gbs, bw_rows[i].copy_gbs, bw_rows[i].triad_gbs,
               (i + 1u < bw_count) ? "," : "");
    }
    printf("  ],\n");

    printf("  \"latency_ns\": [\n");
    for (size_t i = 0; i < lat_count; ++i) {
        printf("    {\"tier\": \"%s\", \"bytes\": %zu, \"ns_per_access\": %.3f, \"accesses\": %" PRIu64 "}%s\n",
               lat_rows[i].tier_label, lat_rows[i].working_set_bytes, lat_rows[i].ns_per_access,
               lat_rows[i].accesses, (i + 1u < lat_count) ? "," : "");
    }
    printf("  ],\n");

    printf("  \"qos_wakeup_us\": {\n");
    printf("    \"interactive\": {\"samples\": %u, \"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f},\n",
           jit_inter->samples, jit_inter->p50_us, jit_inter->p95_us, jit_inter->p99_us, jit_inter->max_us);
    printf("    \"background\": {\"samples\": %u, \"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f}\n",
           jit_bg->samples, jit_bg->p50_us, jit_bg->p95_us, jit_bg->p99_us, jit_bg->max_us);
    printf("  },\n");

    printf("  \"mt_scaling\": [\n");
    for (size_t i = 0; i < scale_count; ++i) {
        printf("    {\"threads\": %u, \"mops_per_sec\": %.3f, \"speedup\": %.3f}%s\n",
               scale_rows[i].threads, scale_rows[i].mops_per_sec, scale_rows[i].speedup,
               (i + 1u < scale_count) ? "," : "");
    }
    printf("  ]\n");
    printf("}\n");
}

static void mb_print_table(const mb_cli_opts_t *opts, uint32_t online_cpus,
                           const mb_bw_row_t *bw_rows, size_t bw_count,
                           const mb_lat_row_t *lat_rows, size_t lat_count,
                           const mb_jitter_stats_t *jit_inter,
                           const mb_jitter_stats_t *jit_bg,
                           const mb_scale_row_t *scale_rows, size_t scale_count)
{
    printf("=== baldur-membench (%s, cpus=%u, threads=%u, quick=%s, dur=%u ms) ===\n\n",
           MB_SCHEMA_VERSION, online_cpus, opts->max_threads, opts->quick ? "yes" : "no", opts->duration_ms);

    printf("1) Sequential Bandwidth (STREAM, GB/s)\n");
    printf("%-12s %6s %10s %10s %10s %10s\n", "Tier", "Thr", "Read", "Write", "Copy", "Triad");
    for (size_t i = 0; i < bw_count; ++i) {
        printf("%-12s %6u %10.2f %10.2f %10.2f %10.2f\n",
               bw_rows[i].tier_label, bw_rows[i].threads,
               bw_rows[i].read_gbs, bw_rows[i].write_gbs, bw_rows[i].copy_gbs, bw_rows[i].triad_gbs);
    }

    printf("\n2) Random Pointer-Chasing Latency (Sattolo 64 B stride)\n");
    printf("%-12s %12s %12s\n", "Tier", "ns/access", "Accesses");
    for (size_t i = 0; i < lat_count; ++i) {
        printf("%-12s %12.2f %12" PRIu64 "\n",
               lat_rows[i].tier_label, lat_rows[i].ns_per_access, lat_rows[i].accesses);
    }

    printf("\n3) P/E & QoS Wakeup Jitter (us)\n");
    printf("%-14s %8s %10s %10s %10s %10s\n", "QoS Class", "Samples", "p50", "p95", "p99", "max");
    printf("%-14s %8u %10.2f %10.2f %10.2f %10.2f\n",
           "Interactive", jit_inter->samples, jit_inter->p50_us, jit_inter->p95_us, jit_inter->p99_us, jit_inter->max_us);
    printf("%-14s %8u %10.2f %10.2f %10.2f %10.2f\n",
           "Background", jit_bg->samples, jit_bg->p50_us, jit_bg->p95_us, jit_bg->p99_us, jit_bg->max_us);

    printf("\n4) Multi-Thread Compute Scaling\n");
    printf("%-8s %14s %10s\n", "Threads", "Mops/s", "Speedup");
    for (size_t i = 0; i < scale_count; ++i) {
        printf("%-8u %14.2f %9.2fx\n",
               scale_rows[i].threads, scale_rows[i].mops_per_sec, scale_rows[i].speedup);
    }
}

static int mb_run_benchmark(const mb_cli_opts_t *opts)
{
    typedef struct {
        size_t bytes;
        const char *label;
    } mb_tier_t;

    static const mb_tier_t full_bw_tiers[] = {
        {32u << 10,  "32KiB-L1"},
        {512u << 10, "512KiB-L2"},
        {4u << 20,   "4MiB-L2"},
        {16u << 20,  "16MiB-LLCC"},
        {64u << 20,  "64MiB-DDR"},
        {128u << 20, "128MiB-DDR"},
    };
    static const mb_tier_t quick_bw_tiers[] = {
        {32u << 10,  "32KiB-L1"},
        {512u << 10, "512KiB-L2"},
        {4u << 20,   "4MiB-L2"},
        {16u << 20,  "16MiB-LLCC"},
        {64u << 20,  "64MiB-DDR"},
    };
    static const mb_tier_t full_lat_tiers[] = {
        {16u << 10,  "16KiB-L1"},
        {64u << 10,  "64KiB-L1"},
        {256u << 10, "256KiB-L2"},
        {1u << 20,   "1MiB-L2"},
        {4u << 20,   "4MiB-L2"},
        {16u << 20,  "16MiB-LLCC"},
        {64u << 20,  "64MiB-DDR"},
    };
    static const mb_tier_t quick_lat_tiers[] = {
        {16u << 10,  "16KiB-L1"},
        {256u << 10, "256KiB-L2"},
        {4u << 20,   "4MiB-L2"},
        {16u << 20,  "16MiB-LLCC"},
        {64u << 20,  "64MiB-DDR"},
    };

    const uint32_t online_cpus = mb_detect_cpus();
    uint32_t thr_set[4];
    size_t thr_cnt = 0;
    thr_set[thr_cnt++] = 1u;
    if (opts->quick) {
        if (opts->max_threads >= 2u) thr_set[thr_cnt++] = 2u;
    } else {
        const uint32_t candidates[3] = {2u, 4u, opts->max_threads};
        for (size_t i = 0; i < 3u; ++i) {
            const uint32_t c = candidates[i];
            if (c <= opts->max_threads && c > thr_set[thr_cnt - 1u]) {
                thr_set[thr_cnt++] = c;
            }
        }
    }

    const mb_tier_t *bw_tiers = opts->quick ? quick_bw_tiers : full_bw_tiers;
    const size_t bw_tier_cnt = opts->quick ? (sizeof(quick_bw_tiers) / sizeof(quick_bw_tiers[0]))
                                           : (sizeof(full_bw_tiers) / sizeof(full_bw_tiers[0]));
    mb_bw_row_t bw_rows[32];
    size_t bw_row_cnt = 0;

    for (size_t ti = 0; ti < bw_tier_cnt; ++ti) {
        for (size_t th = 0; th < thr_cnt && bw_row_cnt < 32u; ++th) {
            /* Test multi-thread primarily on >= 4 MiB tiers (plus 1 thread across every cache tier). */
            if (thr_set[th] > 1u && bw_tiers[ti].bytes < (4u << 20)) continue;
            mb_bw_row_t row;
            row.working_set_bytes = bw_tiers[ti].bytes;
            row.tier_label = bw_tiers[ti].label;
            row.threads = thr_set[th];
            row.read_gbs = mb_measure_stream_op(row.working_set_bytes, row.threads, MB_OP_READ, opts->duration_ms);
            row.write_gbs = mb_measure_stream_op(row.working_set_bytes, row.threads, MB_OP_WRITE, opts->duration_ms);
            row.copy_gbs = mb_measure_stream_op(row.working_set_bytes, row.threads, MB_OP_COPY, opts->duration_ms);
            row.triad_gbs = mb_measure_stream_op(row.working_set_bytes, row.threads, MB_OP_TRIAD, opts->duration_ms);
            bw_rows[bw_row_cnt++] = row;
        }
    }

    const mb_tier_t *lat_tiers = opts->quick ? quick_lat_tiers : full_lat_tiers;
    const size_t lat_cnt = opts->quick ? (sizeof(quick_lat_tiers) / sizeof(quick_lat_tiers[0]))
                                       : (sizeof(full_lat_tiers) / sizeof(full_lat_tiers[0]));
    const size_t max_lat_bytes = lat_tiers[lat_cnt - 1u].bytes;
    uint64_t *lat_buf = (uint64_t *)mb_alloc_aligned(max_lat_bytes);
    if (!lat_buf) {
        fprintf(stderr, "baldur-membench: failed to allocate %zu bytes for latency probe\n", max_lat_bytes);
        return 1;
    }

    mb_lat_row_t lat_rows[12];
    for (size_t i = 0; i < lat_cnt; ++i) {
        lat_rows[i].working_set_bytes = lat_tiers[i].bytes;
        lat_rows[i].tier_label = lat_tiers[i].label;
        lat_rows[i].accesses = 0u;
        lat_rows[i].ns_per_access =
            mb_measure_latency_ns(lat_buf, lat_tiers[i].bytes, opts->duration_ms, &lat_rows[i].accesses);
    }
    free(lat_buf);

    const uint32_t jit_samples = opts->quick ? 48u : 300u;
    const mb_jitter_stats_t jit_inter = mb_measure_wakeup_jitter(true, jit_samples);
    const mb_jitter_stats_t jit_bg = mb_measure_wakeup_jitter(false, jit_samples);

    mb_scale_row_t scale_rows[4];
    size_t scale_cnt = 0;
    double base_mops = 0.0;
    for (size_t i = 0; i < thr_cnt; ++i) {
        const double mops = mb_measure_compute_mops(thr_set[i], opts->duration_ms);
        if (i == 0u) base_mops = mops > 0.0 ? mops : 1.0;
        scale_rows[scale_cnt].threads = thr_set[i];
        scale_rows[scale_cnt].mops_per_sec = mops;
        scale_rows[scale_cnt].speedup = mops / base_mops;
        ++scale_cnt;
    }

    if (opts->json_out) {
        mb_print_json(opts, online_cpus, bw_rows, bw_row_cnt, lat_rows, lat_cnt,
                      &jit_inter, &jit_bg, scale_rows, scale_cnt);
    } else {
        mb_print_table(opts, online_cpus, bw_rows, bw_row_cnt, lat_rows, lat_cnt,
                       &jit_inter, &jit_bg, scale_rows, scale_cnt);
    }
    return 0;
}

#ifndef BALDUR_MEMBENCH_NO_MAIN
static void mb_usage(FILE *out)
{
    fprintf(out,
            "Usage: baldur-membench [OPTIONS]\n"
            "  --quick            Fast CI/smoke pass (shorter durations, 1..2 threads)\n"
            "  --json             Emit machine-readable JSON summary\n"
            "  --threads N        Max worker threads (1..%u, default min(ncpu, 8))\n"
            "  --duration-ms MS   Duration per kernel in ms (default 250; --quick 25)\n"
            "  --help             Show this help\n",
            MB_MAX_THREADS);
}

int main(int argc, char **argv)
{
    mb_cli_opts_t opts;
    opts.quick = false;
    opts.json_out = false;
    const uint32_t detected = mb_detect_cpus();
    opts.max_threads = detected > 8u ? 8u : detected;
    opts.duration_ms = 250u;
    bool custom_dur = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0) {
            opts.quick = true;
            if (!custom_dur) opts.duration_ms = 25u;
        } else if (strcmp(argv[i], "--json") == 0) {
            opts.json_out = true;
        } else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > (long)MB_MAX_THREADS) {
                fprintf(stderr, "Invalid --threads: %ld\n", v);
                return 2;
            }
            opts.max_threads = (uint32_t)v;
        } else if (strcmp(argv[i], "--duration-ms") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v < 5 || v > 30000) {
                fprintf(stderr, "Invalid --duration-ms: %ld\n", v);
                return 2;
            }
            opts.duration_ms = (uint32_t)v;
            custom_dur = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            mb_usage(stdout);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            mb_usage(stderr);
            return 2;
        }
    }
    return mb_run_benchmark(&opts);
}
#endif
