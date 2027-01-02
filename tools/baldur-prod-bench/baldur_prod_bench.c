/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable C11 Productivity & I/O Micro-Benchmark for Baldur (Y700 5th Gen / macOS & Linux).
 *
 * Measures developer / office workload proxies:
 *   1. 4 KiB sequential write & read throughput (MiB/s)
 *   2. 4 KiB random pread/pwrite IOPS, throughput (MiB/s), and p50/p95/p99 latency (us)
 *   3. Filesystem metadata stat/open/close rate (ops/s; proxy for git status / Xcode / VS Code scans)
 *   4. posix_spawn + waitpid process launch latency (us; proxy for clang / swiftc / git helpers)
 *      and POSIX pipe IPC streaming throughput (MiB/s)
 *
 * Usage:
 *   baldur-prod-bench [--quick] [--json] [--dir PATH] [--fsync] [--help]
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define BALDUR_BENCH_BLOCK_BYTES 4096U

typedef struct {
    int quick;
    int json;
    int do_fsync;
    const char *base_dir;
    uint32_t seq_blocks;
    uint32_t rand_ops;
    uint32_t meta_files;
    uint32_t meta_passes;
    uint32_t spawn_runs;
    uint32_t pipe_mib;
} baldur_bench_cfg_t;

typedef struct {
    double write_mib_s;
    double read_mib_s;
    double write_ms;
    double read_ms;
    uint32_t blocks;
} baldur_seq_result_t;

typedef struct {
    double write_iops;
    double write_mib_s;
    double read_iops;
    double read_mib_s;
    double read_p50_us;
    double read_p95_us;
    double read_p99_us;
    double write_p50_us;
    double write_p95_us;
    double write_p99_us;
    uint32_t ops;
} baldur_rand_result_t;

typedef struct {
    double create_ops_s;
    double stat_ops_s;
    double open_close_ops_s;
    double stat_us_per_op;
    double open_close_us_per_op;
    uint32_t files;
    uint32_t stat_ops;
    uint32_t open_close_ops;
} baldur_meta_result_t;

typedef struct {
    double spawn_p50_us;
    double spawn_p95_us;
    double spawn_mean_us;
    double pipe_mib_s;
    uint32_t spawn_runs;
    uint32_t pipe_mib;
} baldur_spawn_ipc_result_t;

typedef struct {
    int ok;
    double total_ms;
    baldur_seq_result_t seq_4k;
    baldur_rand_result_t rand_4k;
    baldur_meta_result_t metadata;
    baldur_spawn_ipc_result_t spawn_ipc;
    char error_msg[128];
} baldur_bench_report_t;

static uint64_t baldur_bench_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t baldur_bench_xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static int baldur_bench_cmp_u64(const void *a, const void *b)
{
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    if (va < vb) return -1;
    if (va > vb) return 1;
    return 0;
}

/* Compute percentile (0..100) in microseconds from sorted nanosecond samples. */
static double baldur_bench_percentile_us(const uint64_t *sorted_ns, size_t count, double pct)
{
    size_t idx;
    if (!sorted_ns || count == 0) return 0.0;
    if (pct <= 0.0) return (double)sorted_ns[0] / 1000.0;
    if (pct >= 100.0) return (double)sorted_ns[count - 1] / 1000.0;
    idx = (size_t)((pct / 100.0) * (double)(count - 1) + 0.5);
    if (idx >= count) idx = count - 1;
    return (double)sorted_ns[idx] / 1000.0;
}

static double baldur_bench_mib_per_sec(uint64_t total_bytes, uint64_t elapsed_ns)
{
    double sec = (elapsed_ns > 0) ? ((double)elapsed_ns / 1e9) : 1e-9;
    return ((double)total_bytes / (1024.0 * 1024.0)) / sec;
}

static double baldur_bench_ops_per_sec(uint64_t ops, uint64_t elapsed_ns)
{
    double sec = (elapsed_ns > 0) ? ((double)elapsed_ns / 1e9) : 1e-9;
    return (double)ops / sec;
}

static void baldur_bench_init_cfg(baldur_bench_cfg_t *cfg, int quick)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->quick = quick ? 1 : 0;
    cfg->base_dir = getenv("TMPDIR");
    if (!cfg->base_dir || !cfg->base_dir[0]) cfg->base_dir = "/tmp";
    if (quick) {
        cfg->seq_blocks = 1024U;   /* 4 MiB sequential */
        cfg->rand_ops = 512U;      /* 512 x 4 KiB random ops */
        cfg->meta_files = 128U;    /* 128 files x 4 passes = 512 stat/open ops */
        cfg->meta_passes = 4U;
        cfg->spawn_runs = 16U;     /* 16 posix_spawn /bin/true runs */
        cfg->pipe_mib = 8U;        /* 8 MiB pipe IPC stream */
    } else {
        cfg->seq_blocks = 8192U;   /* 32 MiB sequential */
        cfg->rand_ops = 4096U;     /* 4096 x 4 KiB random ops */
        cfg->meta_files = 512U;    /* 512 files x 4 passes = 2048 stat/open ops */
        cfg->meta_passes = 4U;
        cfg->spawn_runs = 64U;
        cfg->pipe_mib = 64U;
    }
}

static int baldur_bench_write_full(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;
        off += (size_t)n;
    }
    return 1;
}

static int baldur_bench_read_full(int fd, uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;
        off += (size_t)n;
    }
    return 1;
}

static int baldur_bench_run_io(const char *work_dir, const baldur_bench_cfg_t *cfg,
                               baldur_seq_result_t *seq_out, baldur_rand_result_t *rand_out,
                               char *err_buf, size_t err_cap)
{
    char fpath[PATH_MAX];
    uint8_t wbuf[BALDUR_BENCH_BLOCK_BYTES];
    uint8_t rbuf[BALDUR_BENCH_BLOCK_BYTES];
    uint64_t *lat_w = NULL;
    uint64_t *lat_r = NULL;
    uint64_t rng = 0xB41D000170054850ULL;
    uint64_t t0, t1, w_ns, r_ns, rw_total_ns = 0, rr_total_ns = 0;
    uint32_t i;
    int fd = -1;
    int ok = 0;

    if (snprintf(fpath, sizeof(fpath), "%s/io_4k.bin", work_dir) >= (int)sizeof(fpath)) {
        snprintf(err_buf, err_cap, "io path too long");
        return 0;
    }
    for (i = 0; i < BALDUR_BENCH_BLOCK_BYTES; ++i) {
        wbuf[i] = (uint8_t)((i * 131U + 17U) & 0xFFU);
    }

    fd = open(fpath, O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (fd < 0) {
        snprintf(err_buf, err_cap, "open io_4k.bin failed (errno=%d)", errno);
        return 0;
    }

    /* 1a. 4K Sequential Write */
    t0 = baldur_bench_now_ns();
    for (i = 0; i < cfg->seq_blocks; ++i) {
        wbuf[0] = (uint8_t)(i & 0xFFU);
        if (!baldur_bench_write_full(fd, wbuf, BALDUR_BENCH_BLOCK_BYTES)) {
            snprintf(err_buf, err_cap, "seq write failed (errno=%d)", errno);
            goto cleanup;
        }
    }
    if (cfg->do_fsync && fsync(fd) != 0) {
        snprintf(err_buf, err_cap, "seq fsync failed (errno=%d)", errno);
        goto cleanup;
    }
    t1 = baldur_bench_now_ns();
    w_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    /* 1b. 4K Sequential Read */
    if (lseek(fd, 0, SEEK_SET) != 0) {
        snprintf(err_buf, err_cap, "lseek failed (errno=%d)", errno);
        goto cleanup;
    }
    t0 = baldur_bench_now_ns();
    for (i = 0; i < cfg->seq_blocks; ++i) {
        if (!baldur_bench_read_full(fd, rbuf, BALDUR_BENCH_BLOCK_BYTES)) {
            snprintf(err_buf, err_cap, "seq read failed (errno=%d)", errno);
            goto cleanup;
        }
        if (rbuf[0] != (uint8_t)(i & 0xFFU)) {
            snprintf(err_buf, err_cap, "seq read data mismatch at block %u", i);
            goto cleanup;
        }
    }
    t1 = baldur_bench_now_ns();
    r_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    seq_out->blocks = cfg->seq_blocks;
    seq_out->write_ms = (double)w_ns / 1e6;
    seq_out->read_ms = (double)r_ns / 1e6;
    seq_out->write_mib_s = baldur_bench_mib_per_sec((uint64_t)cfg->seq_blocks * BALDUR_BENCH_BLOCK_BYTES, w_ns);
    seq_out->read_mib_s = baldur_bench_mib_per_sec((uint64_t)cfg->seq_blocks * BALDUR_BENCH_BLOCK_BYTES, r_ns);

    /* 2. 4K Random Write & Read (pread / pwrite) */
    lat_w = (uint64_t *)calloc(cfg->rand_ops, sizeof(uint64_t));
    lat_r = (uint64_t *)calloc(cfg->rand_ops, sizeof(uint64_t));
    if (!lat_w || !lat_r) {
        snprintf(err_buf, err_cap, "oom allocating latency arrays");
        goto cleanup;
    }

    t0 = baldur_bench_now_ns();
    for (i = 0; i < cfg->rand_ops; ++i) {
        uint64_t blk = baldur_bench_xorshift64(&rng) % cfg->seq_blocks;
        off_t off = (off_t)(blk * BALDUR_BENCH_BLOCK_BYTES);
        uint64_t op0 = baldur_bench_now_ns();
        ssize_t n = pwrite(fd, wbuf, BALDUR_BENCH_BLOCK_BYTES, off);
        uint64_t op1 = baldur_bench_now_ns();
        if (n != (ssize_t)BALDUR_BENCH_BLOCK_BYTES) {
            snprintf(err_buf, err_cap, "rand pwrite failed (errno=%d)", errno);
            goto cleanup;
        }
        lat_w[i] = (op1 > op0) ? (op1 - op0) : 1ULL;
    }
    if (cfg->do_fsync && fsync(fd) != 0) {
        snprintf(err_buf, err_cap, "rand fsync failed (errno=%d)", errno);
        goto cleanup;
    }
    t1 = baldur_bench_now_ns();
    rw_total_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    t0 = baldur_bench_now_ns();
    for (i = 0; i < cfg->rand_ops; ++i) {
        uint64_t blk = baldur_bench_xorshift64(&rng) % cfg->seq_blocks;
        off_t off = (off_t)(blk * BALDUR_BENCH_BLOCK_BYTES);
        uint64_t op0 = baldur_bench_now_ns();
        ssize_t n = pread(fd, rbuf, BALDUR_BENCH_BLOCK_BYTES, off);
        uint64_t op1 = baldur_bench_now_ns();
        if (n != (ssize_t)BALDUR_BENCH_BLOCK_BYTES) {
            snprintf(err_buf, err_cap, "rand pread failed (errno=%d)", errno);
            goto cleanup;
        }
        lat_r[i] = (op1 > op0) ? (op1 - op0) : 1ULL;
    }
    t1 = baldur_bench_now_ns();
    rr_total_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    qsort(lat_w, cfg->rand_ops, sizeof(uint64_t), baldur_bench_cmp_u64);
    qsort(lat_r, cfg->rand_ops, sizeof(uint64_t), baldur_bench_cmp_u64);

    rand_out->ops = cfg->rand_ops;
    rand_out->write_iops = baldur_bench_ops_per_sec(cfg->rand_ops, rw_total_ns);
    rand_out->write_mib_s = baldur_bench_mib_per_sec((uint64_t)cfg->rand_ops * BALDUR_BENCH_BLOCK_BYTES, rw_total_ns);
    rand_out->read_iops = baldur_bench_ops_per_sec(cfg->rand_ops, rr_total_ns);
    rand_out->read_mib_s = baldur_bench_mib_per_sec((uint64_t)cfg->rand_ops * BALDUR_BENCH_BLOCK_BYTES, rr_total_ns);
    rand_out->write_p50_us = baldur_bench_percentile_us(lat_w, cfg->rand_ops, 50.0);
    rand_out->write_p95_us = baldur_bench_percentile_us(lat_w, cfg->rand_ops, 95.0);
    rand_out->write_p99_us = baldur_bench_percentile_us(lat_w, cfg->rand_ops, 99.0);
    rand_out->read_p50_us = baldur_bench_percentile_us(lat_r, cfg->rand_ops, 50.0);
    rand_out->read_p95_us = baldur_bench_percentile_us(lat_r, cfg->rand_ops, 95.0);
    rand_out->read_p99_us = baldur_bench_percentile_us(lat_r, cfg->rand_ops, 99.0);
    ok = 1;

cleanup:
    free(lat_w);
    free(lat_r);
    if (fd >= 0) close(fd);
    (void)unlink(fpath);
    return ok;
}

static int baldur_bench_run_metadata(const char *work_dir, const baldur_bench_cfg_t *cfg,
                                     baldur_meta_result_t *out, char *err_buf, size_t err_cap)
{
    char mdir[PATH_MAX];
    char fpath[PATH_MAX + 32];
    uint32_t i, p, created = 0;
    uint64_t t0, t1, create_ns, stat_ns, open_ns;
    int ok = 0;

    if (snprintf(mdir, sizeof(mdir), "%s/meta", work_dir) >= (int)(PATH_MAX - 32)) {
        snprintf(err_buf, err_cap, "meta dir path too long");
        return 0;
    }
    if (mkdir(mdir, 0700) != 0) {
        snprintf(err_buf, err_cap, "mkdir meta failed (errno=%d)", errno);
        return 0;
    }

    t0 = baldur_bench_now_ns();
    for (i = 0; i < cfg->meta_files; ++i) {
        int fd;
        int nw = snprintf(fpath, sizeof(fpath), "%s/f_%05u.tmp", mdir, i);
        if (nw < 0 || (size_t)nw >= sizeof(fpath)) {
            snprintf(err_buf, err_cap, "meta file path too long");
            goto cleanup;
        }
        fd = open(fpath, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (fd < 0) {
            snprintf(err_buf, err_cap, "meta create failed (errno=%d)", errno);
            goto cleanup;
        }
        (void)close(fd);
        ++created;
    }
    t1 = baldur_bench_now_ns();
    create_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    /* stat() pass */
    t0 = baldur_bench_now_ns();
    for (p = 0; p < cfg->meta_passes; ++p) {
        for (i = 0; i < cfg->meta_files; ++i) {
            struct stat st;
            int nw = snprintf(fpath, sizeof(fpath), "%s/f_%05u.tmp", mdir, i);
            if (nw < 0 || (size_t)nw >= sizeof(fpath) || stat(fpath, &st) != 0) {
                snprintf(err_buf, err_cap, "meta stat failed (errno=%d)", errno);
                goto cleanup;
            }
        }
    }
    t1 = baldur_bench_now_ns();
    stat_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    /* open()+close() pass */
    t0 = baldur_bench_now_ns();
    for (p = 0; p < cfg->meta_passes; ++p) {
        for (i = 0; i < cfg->meta_files; ++i) {
            int fd;
            int nw = snprintf(fpath, sizeof(fpath), "%s/f_%05u.tmp", mdir, i);
            if (nw < 0 || (size_t)nw >= sizeof(fpath)) {
                snprintf(err_buf, err_cap, "meta open path too long");
                goto cleanup;
            }
            fd = open(fpath, O_RDONLY);
            if (fd < 0) {
                snprintf(err_buf, err_cap, "meta open failed (errno=%d)", errno);
                goto cleanup;
            }
            (void)close(fd);
        }
    }
    t1 = baldur_bench_now_ns();
    open_ns = (t1 > t0) ? (t1 - t0) : 1ULL;

    out->files = cfg->meta_files;
    out->stat_ops = cfg->meta_files * cfg->meta_passes;
    out->open_close_ops = cfg->meta_files * cfg->meta_passes;
    out->create_ops_s = baldur_bench_ops_per_sec(cfg->meta_files, create_ns);
    out->stat_ops_s = baldur_bench_ops_per_sec(out->stat_ops, stat_ns);
    out->open_close_ops_s = baldur_bench_ops_per_sec(out->open_close_ops, open_ns);
    out->stat_us_per_op = ((double)stat_ns / 1000.0) / (double)out->stat_ops;
    out->open_close_us_per_op = ((double)open_ns / 1000.0) / (double)out->open_close_ops;
    ok = 1;

cleanup:
    for (i = 0; i < created; ++i) {
        int nw = snprintf(fpath, sizeof(fpath), "%s/f_%05u.tmp", mdir, i);
        if (nw > 0 && (size_t)nw < sizeof(fpath)) (void)unlink(fpath);
    }
    (void)rmdir(mdir);
    return ok;
}

static const char *baldur_bench_find_true_bin(void)
{
    if (access("/usr/bin/true", X_OK) == 0) return "/usr/bin/true";
    if (access("/bin/true", X_OK) == 0) return "/bin/true";
    return NULL;
}

static int baldur_bench_run_spawn_ipc(const baldur_bench_cfg_t *cfg, baldur_spawn_ipc_result_t *out,
                                      char *err_buf, size_t err_cap)
{
    const char *true_bin = baldur_bench_find_true_bin();
    uint64_t *lat = NULL;
    uint64_t sum_ns = 0;
    uint32_t i;
    int pfd[2] = {-1, -1};
    pid_t pid;
    uint64_t t0, t1, pipe_ns;
    const size_t chunk_sz = 65536U;
    uint64_t total_bytes = (uint64_t)cfg->pipe_mib * 1024ULL * 1024ULL;
    int status = 0;

    if (!true_bin) {
        snprintf(err_buf, err_cap, "cannot locate /usr/bin/true or /bin/true");
        return 0;
    }

    lat = (uint64_t *)calloc(cfg->spawn_runs, sizeof(uint64_t));
    if (!lat) {
        snprintf(err_buf, err_cap, "oom allocating spawn latency array");
        return 0;
    }

    for (i = 0; i < cfg->spawn_runs; ++i) {
        char *spawn_argv[2];
        pid_t child = 0;
        int rc;
        spawn_argv[0] = (char *)"true";
        spawn_argv[1] = NULL;
        t0 = baldur_bench_now_ns();
        rc = posix_spawn(&child, true_bin, NULL, NULL, spawn_argv, environ);
        if (rc != 0) {
            free(lat);
            snprintf(err_buf, err_cap, "posix_spawn failed (%d)", rc);
            return 0;
        }
        while (waitpid(child, &status, 0) < 0) {
            if (errno == EINTR) continue;
            free(lat);
            snprintf(err_buf, err_cap, "waitpid failed (errno=%d)", errno);
            return 0;
        }
        t1 = baldur_bench_now_ns();
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            free(lat);
            snprintf(err_buf, err_cap, "spawned child returned non-zero status");
            return 0;
        }
        lat[i] = (t1 > t0) ? (t1 - t0) : 1ULL;
        sum_ns += lat[i];
    }

    qsort(lat, cfg->spawn_runs, sizeof(uint64_t), baldur_bench_cmp_u64);
    out->spawn_runs = cfg->spawn_runs;
    out->spawn_p50_us = baldur_bench_percentile_us(lat, cfg->spawn_runs, 50.0);
    out->spawn_p95_us = baldur_bench_percentile_us(lat, cfg->spawn_runs, 95.0);
    out->spawn_mean_us = ((double)sum_ns / 1000.0) / (double)cfg->spawn_runs;
    free(lat);

    /* Pipe IPC streaming throughput */
    if (pipe(pfd) != 0) {
        snprintf(err_buf, err_cap, "pipe failed (errno=%d)", errno);
        return 0;
    }
    t0 = baldur_bench_now_ns();
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        snprintf(err_buf, err_cap, "fork failed (errno=%d)", errno);
        return 0;
    }
    if (pid == 0) {
        uint8_t *wchunk = (uint8_t *)malloc(chunk_sz);
        uint64_t rem = total_bytes;
        close(pfd[0]);
        if (!wchunk) _exit(2);
        memset(wchunk, 0x5A, chunk_sz);
        while (rem > 0) {
            size_t step = (rem < chunk_sz) ? (size_t)rem : chunk_sz;
            if (!baldur_bench_write_full(pfd[1], wchunk, step)) {
                free(wchunk);
                close(pfd[1]);
                _exit(3);
            }
            rem -= step;
        }
        free(wchunk);
        close(pfd[1]);
        _exit(0);
    } else {
        uint8_t *rchunk = (uint8_t *)malloc(chunk_sz);
        uint64_t got = 0;
        close(pfd[1]);
        if (!rchunk) {
            close(pfd[0]);
            (void)waitpid(pid, &status, 0);
            snprintf(err_buf, err_cap, "oom allocating pipe buffer");
            return 0;
        }
        while (got < total_bytes) {
            ssize_t n = read(pfd[0], rchunk, chunk_sz);
            if (n < 0) {
                if (errno == EINTR) continue;
                free(rchunk);
                close(pfd[0]);
                (void)waitpid(pid, &status, 0);
                snprintf(err_buf, err_cap, "pipe read failed (errno=%d)", errno);
                return 0;
            }
            if (n == 0) break;
            got += (uint64_t)n;
        }
        free(rchunk);
        close(pfd[0]);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        t1 = baldur_bench_now_ns();
        if (got != total_bytes || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            snprintf(err_buf, err_cap, "pipe transfer incomplete (got=%" PRIu64 "/%" PRIu64 ")", got, total_bytes);
            return 0;
        }
        pipe_ns = (t1 > t0) ? (t1 - t0) : 1ULL;
        out->pipe_mib = cfg->pipe_mib;
        out->pipe_mib_s = baldur_bench_mib_per_sec(total_bytes, pipe_ns);
    }
    return 1;
}

static int baldur_prod_bench_run(const baldur_bench_cfg_t *cfg, baldur_bench_report_t *rep)
{
    char tmpl[PATH_MAX];
    char *work_dir;
    uint64_t t0, t1;

    memset(rep, 0, sizeof(*rep));
    t0 = baldur_bench_now_ns();

    if (snprintf(tmpl, sizeof(tmpl), "%s/baldur-prod-bench-XXXXXX", cfg->base_dir) >= (int)sizeof(tmpl)) {
        snprintf(rep->error_msg, sizeof(rep->error_msg), "base dir path too long");
        return 0;
    }
    work_dir = mkdtemp(tmpl);
    if (!work_dir) {
        snprintf(rep->error_msg, sizeof(rep->error_msg), "mkdtemp failed (errno=%d)", errno);
        return 0;
    }

    if (!baldur_bench_run_io(work_dir, cfg, &rep->seq_4k, &rep->rand_4k, rep->error_msg, sizeof(rep->error_msg))) {
        (void)rmdir(work_dir);
        return 0;
    }
    if (!baldur_bench_run_metadata(work_dir, cfg, &rep->metadata, rep->error_msg, sizeof(rep->error_msg))) {
        (void)rmdir(work_dir);
        return 0;
    }
    if (!baldur_bench_run_spawn_ipc(cfg, &rep->spawn_ipc, rep->error_msg, sizeof(rep->error_msg))) {
        (void)rmdir(work_dir);
        return 0;
    }

    (void)rmdir(work_dir);
    t1 = baldur_bench_now_ns();
    rep->total_ms = (double)((t1 > t0) ? (t1 - t0) : 1ULL) / 1e6;
    rep->ok = 1;
    return 1;
}

static int baldur_prod_bench_format_json(const baldur_bench_cfg_t *cfg, const baldur_bench_report_t *r,
                                         char *out, size_t out_cap)
{
#if defined(__APPLE__)
    const char *plat = "darwin";
#elif defined(__linux__)
    const char *plat = "linux";
#else
    const char *plat = "posix";
#endif
    int n = snprintf(
        out, out_cap,
        "{\n"
        "  \"tool\": \"baldur-prod-bench\",\n"
        "  \"schema_version\": 1,\n"
        "  \"platform\": \"%s\",\n"
        "  \"mode\": \"%s\",\n"
        "  \"fsync\": %s,\n"
        "  \"ok\": %s,\n"
        "  \"total_ms\": %.2f,\n"
        "  \"seq_4k\": {\n"
        "    \"blocks\": %u,\n"
        "    \"write_mib_s\": %.2f,\n"
        "    \"read_mib_s\": %.2f,\n"
        "    \"write_ms\": %.2f,\n"
        "    \"read_ms\": %.2f\n"
        "  },\n"
        "  \"rand_4k\": {\n"
        "    \"ops\": %u,\n"
        "    \"write_iops\": %.1f,\n"
        "    \"write_mib_s\": %.2f,\n"
        "    \"read_iops\": %.1f,\n"
        "    \"read_mib_s\": %.2f,\n"
        "    \"write_p50_us\": %.2f,\n"
        "    \"write_p95_us\": %.2f,\n"
        "    \"write_p99_us\": %.2f,\n"
        "    \"read_p50_us\": %.2f,\n"
        "    \"read_p95_us\": %.2f,\n"
        "    \"read_p99_us\": %.2f\n"
        "  },\n"
        "  \"metadata\": {\n"
        "    \"files\": %u,\n"
        "    \"create_ops_s\": %.1f,\n"
        "    \"stat_ops\": %u,\n"
        "    \"stat_ops_s\": %.1f,\n"
        "    \"stat_us_per_op\": %.2f,\n"
        "    \"open_close_ops\": %u,\n"
        "    \"open_close_ops_s\": %.1f,\n"
        "    \"open_close_us_per_op\": %.2f\n"
        "  },\n"
        "  \"spawn_ipc\": {\n"
        "    \"spawn_runs\": %u,\n"
        "    \"spawn_p50_us\": %.2f,\n"
        "    \"spawn_p95_us\": %.2f,\n"
        "    \"spawn_mean_us\": %.2f,\n"
        "    \"pipe_mib\": %u,\n"
        "    \"pipe_mib_s\": %.2f\n"
        "  }\n"
        "}\n",
        plat, cfg->quick ? "quick" : "full", cfg->do_fsync ? "true" : "false",
        r->ok ? "true" : "false", r->total_ms,
        r->seq_4k.blocks, r->seq_4k.write_mib_s, r->seq_4k.read_mib_s, r->seq_4k.write_ms, r->seq_4k.read_ms,
        r->rand_4k.ops, r->rand_4k.write_iops, r->rand_4k.write_mib_s, r->rand_4k.read_iops, r->rand_4k.read_mib_s,
        r->rand_4k.write_p50_us, r->rand_4k.write_p95_us, r->rand_4k.write_p99_us,
        r->rand_4k.read_p50_us, r->rand_4k.read_p95_us, r->rand_4k.read_p99_us,
        r->metadata.files, r->metadata.create_ops_s,
        r->metadata.stat_ops, r->metadata.stat_ops_s, r->metadata.stat_us_per_op,
        r->metadata.open_close_ops, r->metadata.open_close_ops_s, r->metadata.open_close_us_per_op,
        r->spawn_ipc.spawn_runs, r->spawn_ipc.spawn_p50_us, r->spawn_ipc.spawn_p95_us, r->spawn_ipc.spawn_mean_us,
        r->spawn_ipc.pipe_mib, r->spawn_ipc.pipe_mib_s);
    return n > 0 && (size_t)n < out_cap;
}

#if !defined(BALDUR_PROD_BENCH_LIB_ONLY)

static void baldur_bench_usage(void)
{
    printf("Usage: baldur-prod-bench [--quick] [--json] [--dir PATH] [--fsync] [--help]\n");
}

int main(int argc, char **argv)
{
    baldur_bench_cfg_t cfg;
    baldur_bench_report_t rep;
    int quick = 0, json = 0, do_fsync = 0;
    const char *dir_override = NULL;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0) {
            quick = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "--fsync") == 0) {
            do_fsync = 1;
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            dir_override = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            baldur_bench_usage();
            return 0;
        } else {
            fprintf(stderr, "baldur-prod-bench: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    baldur_bench_init_cfg(&cfg, quick);
    cfg.json = json;
    cfg.do_fsync = do_fsync;
    if (dir_override) cfg.base_dir = dir_override;

    if (!baldur_prod_bench_run(&cfg, &rep)) {
        fprintf(stderr, "baldur-prod-bench: FAIL: %s\n", rep.error_msg);
        return 1;
    }

    if (cfg.json) {
        char buf[4096];
        if (!baldur_prod_bench_format_json(&cfg, &rep, buf, sizeof(buf))) {
            fprintf(stderr, "baldur-prod-bench: JSON buffer overflow\n");
            return 1;
        }
        fputs(buf, stdout);
    } else {
        printf("baldur-prod-bench (%s, fsync=%d, total=%.1f ms)\n",
               cfg.quick ? "quick" : "full", cfg.do_fsync, rep.total_ms);
        printf("  seq_4k   : write=%.1f MiB/s  read=%.1f MiB/s (%u blocks)\n",
               rep.seq_4k.write_mib_s, rep.seq_4k.read_mib_s, rep.seq_4k.blocks);
        printf("  rand_4k  : write=%.0f IOPS (p50=%.1f us p95=%.1f us)  read=%.0f IOPS (p50=%.1f us p95=%.1f us)\n",
               rep.rand_4k.write_iops, rep.rand_4k.write_p50_us, rep.rand_4k.write_p95_us,
               rep.rand_4k.read_iops, rep.rand_4k.read_p50_us, rep.rand_4k.read_p95_us);
        printf("  metadata : create=%.0f/s  stat=%.0f/s (%.2f us)  open+close=%.0f/s (%.2f us)\n",
               rep.metadata.create_ops_s, rep.metadata.stat_ops_s, rep.metadata.stat_us_per_op,
               rep.metadata.open_close_ops_s, rep.metadata.open_close_us_per_op);
        printf("  spawn_ipc: spawn p50=%.1f us p95=%.1f us mean=%.1f us  pipe=%.1f MiB/s\n",
               rep.spawn_ipc.spawn_p50_us, rep.spawn_ipc.spawn_p95_us, rep.spawn_ipc.spawn_mean_us,
               rep.spawn_ipc.pipe_mib_s);
    }
    return 0;
}

#endif /* !BALDUR_PROD_BENCH_LIB_ONLY */
