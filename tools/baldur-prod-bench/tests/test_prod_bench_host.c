/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan + UBSan unit & smoke tests for tools/baldur-prod-bench/baldur_prod_bench.c. */

#define BALDUR_PROD_BENCH_LIB_ONLY 1
#include "../baldur_prod_bench.c"

#include <dirent.h>
#include <math.h>

static unsigned g_checks = 0;
#define CHECK(expr)                                                                               \
    do {                                                                                          \
        if (!(expr)) {                                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                       \
            exit(1);                                                                              \
        }                                                                                         \
        ++g_checks;                                                                               \
    } while (0)

static void test_stats_helpers(void)
{
    /* xorshift64* determinism and zero-state recovery */
    uint64_t s1 = 0, s2 = 0;
    uint64_t a = baldur_bench_xorshift64(&s1);
    uint64_t b = baldur_bench_xorshift64(&s2);
    CHECK(a != 0 && a == b && s1 == s2);

    /* Percentile helper on sorted nanosecond arrays */
    uint64_t samples[10] = {9000, 1000, 5000, 3000, 7000, 2000, 10000, 4000, 8000, 6000};
    qsort(samples, 10, sizeof(uint64_t), baldur_bench_cmp_u64);
    CHECK(samples[0] == 1000 && samples[9] == 10000);
    CHECK(fabs(baldur_bench_percentile_us(samples, 10, 0.0) - 1.0) < 1e-6);
    CHECK(fabs(baldur_bench_percentile_us(samples, 10, 50.0) - 6.0) < 1e-6);
    CHECK(fabs(baldur_bench_percentile_us(samples, 10, 100.0) - 10.0) < 1e-6);
    CHECK(baldur_bench_percentile_us(NULL, 0, 50.0) == 0.0);

    /* Rate helpers: 1 MiB in 0.5 s == 2.0 MiB/s; zero elapsed clamped safely */
    CHECK(fabs(baldur_bench_mib_per_sec(1024ULL * 1024ULL, 500000000ULL) - 2.0) < 1e-6);
    CHECK(fabs(baldur_bench_ops_per_sec(500ULL, 250000000ULL) - 2000.0) < 1e-6);
    CHECK(isfinite(baldur_bench_mib_per_sec(4096ULL, 0ULL)));
    CHECK(isfinite(baldur_bench_ops_per_sec(10ULL, 0ULL)));
}

static unsigned count_entries(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    unsigned n = 0;
    if (!d) return 9999U;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        ++n;
    }
    closedir(d);
    return n;
}

static void test_end_to_end_quick_bench(void)
{
    char root_tmpl[] = "/tmp/baldur-prod-bench-test-XXXXXX";
    char *root = mkdtemp(root_tmpl);
    CHECK(root != NULL);

    baldur_bench_cfg_t cfg;
    baldur_bench_init_cfg(&cfg, 1);
    cfg.base_dir = root;
    cfg.seq_blocks = 128U;
    cfg.rand_ops = 64U;
    cfg.meta_files = 32U;
    cfg.meta_passes = 2U;
    cfg.spawn_runs = 6U;
    cfg.pipe_mib = 2U;

    baldur_bench_report_t rep;
    CHECK(baldur_prod_bench_run(&cfg, &rep) == 1);
    CHECK(rep.ok == 1 && rep.total_ms > 0.0);
    CHECK(rep.seq_4k.write_mib_s > 0.0 && rep.seq_4k.read_mib_s > 0.0);
    CHECK(rep.rand_4k.write_iops > 0.0 && rep.rand_4k.read_iops > 0.0);
    CHECK(rep.rand_4k.read_p50_us <= rep.rand_4k.read_p95_us &&
          rep.rand_4k.read_p95_us <= rep.rand_4k.read_p99_us);
    CHECK(rep.rand_4k.write_p50_us <= rep.rand_4k.write_p95_us &&
          rep.rand_4k.write_p95_us <= rep.rand_4k.write_p99_us);
    CHECK(rep.metadata.create_ops_s > 0.0 && rep.metadata.stat_ops_s > 0.0 && rep.metadata.open_close_ops_s > 0.0);
    CHECK(rep.spawn_ipc.spawn_runs == 6U && rep.spawn_ipc.spawn_p50_us > 0.0 && rep.spawn_ipc.pipe_mib_s > 0.0);

    /* Ensure zero leftover scratch directories/files inside root */
    CHECK(count_entries(root) == 0U);
    CHECK(rmdir(root) == 0);

    /* Validate JSON formatter output */
    char json[4096];
    CHECK(baldur_prod_bench_format_json(&cfg, &rep, json, sizeof(json)) == 1);
    CHECK(strstr(json, "\"tool\": \"baldur-prod-bench\"") != NULL);
    CHECK(strstr(json, "\"ok\": true") != NULL);
    CHECK(strstr(json, "\"seq_4k\":") != NULL);
    CHECK(strstr(json, "\"rand_4k\":") != NULL);
    CHECK(strstr(json, "\"metadata\":") != NULL);
    CHECK(strstr(json, "\"spawn_ipc\":") != NULL);
}

int main(void)
{
    test_stats_helpers();
    test_end_to_end_quick_bench();
    printf("baldur-prod-bench host: all tests passed (%u checks)\n", g_checks);
    return 0;
}
