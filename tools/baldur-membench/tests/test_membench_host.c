/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host unit test suite for tools/baldur-membench/baldur_membench.c:
 *   1. Sattolo cycle full-coverage Hamiltonian permutation invariant (multiple sizes & seeds).
 *   2. STREAM bandwidth arithmetic (Read/Write 1x, Copy 2x, Triad 3x) & percentile calculation.
 *   3. End-to-end --quick --json execution, JSON schema validation, and finite positive metrics.
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define BALDUR_MEMBENCH_NO_MAIN
#include "../baldur_membench.c"

#include <math.h>
#include <sys/wait.h>

#define MB_CHECK(cond)                                                              \
    do {                                                                            \
        if (!(cond)) {                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            abort();                                                                \
        }                                                                           \
    } while (0)

static void test_sattolo_full_coverage_invariant(void)
{
    static const size_t sizes[] = {1u, 2u, 7u, 64u, 256u, 4096u, 16384u};
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        const size_t n = sizes[s];
        uint64_t *buf = (uint64_t *)mb_alloc_aligned(n * MB_CACHELINE_BYTES);
        MB_CHECK(buf != NULL);
        for (uint64_t seed = 1u; seed <= 3u; ++seed) {
            MB_CHECK(mb_build_sattolo_cycle(buf, n, seed * 0x100000001b3ULL));
            MB_CHECK(mb_verify_sattolo_cycle(buf, n));
            /* For n >= 2, Sattolo produces a derangement (no fixed point buf[i*stride] == i). */
            if (n >= 2u) {
                for (size_t i = 0; i < n; ++i) {
                    MB_CHECK(buf[i * MB_STRIDE_U64] != (uint64_t)i);
                }
            }
        }
        /* Corrupt into two disjoint cycles and confirm verifier rejects it! */
        if (n >= 4u) {
            buf[0 * MB_STRIDE_U64] = 0u;
            MB_CHECK(!mb_verify_sattolo_cycle(buf, n));
        }
        free(buf);
    }
    printf("[membench] Sattolo full-coverage & derangement invariant: PASS\n");
}

static void test_bandwidth_and_percentile_math(void)
{
    /* 64 MiB moved in 1 ms = 67.108864 GB/s (decimal 10^9 B/s). */
    const double bw_read = mb_calc_bw_gbs((double)(64u << 20) * mb_stream_op_bytes_factor(MB_OP_READ), 1000000ULL);
    const double bw_copy = mb_calc_bw_gbs((double)(64u << 20) * mb_stream_op_bytes_factor(MB_OP_COPY), 2000000ULL);
    const double bw_triad = mb_calc_bw_gbs((double)(64u << 20) * mb_stream_op_bytes_factor(MB_OP_TRIAD), 3000000ULL);
    MB_CHECK(fabs(bw_read - 67.108864) < 1e-4);
    MB_CHECK(fabs(bw_copy - 67.108864) < 1e-4);
    MB_CHECK(fabs(bw_triad - 67.108864) < 1e-4);
    MB_CHECK(mb_calc_bw_gbs(1000.0, 0u) == 0.0);

    double samples[100];
    for (size_t i = 0; i < 100u; ++i) samples[i] = (double)(i + 1u);
    MB_CHECK(fabs(mb_calc_percentile(samples, 100u, 50.0) - 50.0) < 1e-9);
    MB_CHECK(fabs(mb_calc_percentile(samples, 100u, 95.0) - 95.0) < 1e-9);
    MB_CHECK(fabs(mb_calc_percentile(samples, 100u, 99.0) - 99.0) < 1e-9);
    MB_CHECK(fabs(mb_calc_percentile(samples, 100u, 100.0) - 100.0) < 1e-9);
    MB_CHECK(fabs(mb_calc_percentile(samples, 100u, 0.0) - 1.0) < 1e-9);
    printf("[membench] Bandwidth factor & percentile math: PASS\n");
}

static void test_quick_json_execution_and_schema(void)
{
    int pipefd[2];
    MB_CHECK(pipe(pipefd) == 0);

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    MB_CHECK(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(99);
        close(pipefd[1]);
        mb_cli_opts_t opts;
        opts.quick = true;
        opts.json_out = true;
        opts.max_threads = 2u;
        opts.duration_ms = 10u;
        const int rc = mb_run_benchmark(&opts);
        fflush(stdout);
        _exit(rc);
    }

    close(pipefd[1]);
    size_t cap = 16384u;
    size_t used = 0u;
    char *json = (char *)malloc(cap);
    MB_CHECK(json != NULL);
    for (;;) {
        if (used + 4096u > cap) {
            cap *= 2u;
            char *next = (char *)realloc(json, cap);
            MB_CHECK(next != NULL);
            json = next;
        }
        ssize_t n = read(pipefd[0], json + used, cap - used - 1u);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pipefd[0]);
    json[used] = '\0';

    int status = 0;
    MB_CHECK(waitpid(pid, &status, 0) == pid);
    MB_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Validate balanced JSON structure and required schema keys & tiers. */
    MB_CHECK(used > 200u);
    MB_CHECK(json[0] == '{');
    MB_CHECK(strstr(json, "\"schema\": \"baldur-membench/1\"") != NULL);
    MB_CHECK(strstr(json, "\"platform\":") != NULL);
    MB_CHECK(strstr(json, "\"bandwidth_gbs\": [") != NULL);
    MB_CHECK(strstr(json, "\"32KiB-L1\"") != NULL);
    MB_CHECK(strstr(json, "\"16MiB-LLCC\"") != NULL);
    MB_CHECK(strstr(json, "\"64MiB-DDR\"") != NULL);
    MB_CHECK(strstr(json, "\"latency_ns\": [") != NULL);
    MB_CHECK(strstr(json, "\"16KiB-L1\"") != NULL);
    MB_CHECK(strstr(json, "\"qos_wakeup_us\":") != NULL);
    MB_CHECK(strstr(json, "\"interactive\":") != NULL);
    MB_CHECK(strstr(json, "\"background\":") != NULL);
    MB_CHECK(strstr(json, "\"mt_scaling\": [") != NULL);
    MB_CHECK(strstr(json, "nan") == NULL && strstr(json, "inf") == NULL);

    int braces = 0, brackets = 0;
    bool in_str = false;
    for (size_t i = 0; i < used; ++i) {
        if (json[i] == '"' && (i == 0u || json[i - 1u] != '\\')) in_str = !in_str;
        if (in_str) continue;
        if (json[i] == '{') ++braces;
        else if (json[i] == '}') --braces;
        else if (json[i] == '[') ++brackets;
        else if (json[i] == ']') --brackets;
        MB_CHECK(braces >= 0 && brackets >= 0);
    }
    MB_CHECK(!in_str && braces == 0 && brackets == 0);
    free(json);
    printf("[membench] End-to-end --quick --json execution & schema validation: PASS\n");
}

int main(void)
{
    test_sattolo_full_coverage_invariant();
    test_bandwidth_and_percentile_math();
    test_quick_json_execution_and_schema();
    printf("ALL BALDUR-MEMBENCH HOST TESTS PASSED.\n");
    return 0;
}
