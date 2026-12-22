// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C11 analyzer for GPU and display FrameTrace rings (shared by baldur-bench and host unit tests).
#ifndef BALDUR_FRAME_TRACE_ANALYZE_H
#define BALDUR_FRAME_TRACE_ANALYZE_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/soc/frametrace/FrameTrace.h"

typedef struct BaldurDist {
    size_t n;
    double min_v, p50, p95, p99, max_v, mean;
} BaldurDist;

typedef struct BaldurTraceSummary {
    uint64_t gpu_events;
    uint64_t display_events;
    int gpu_wrapped;
    int display_wrapped;
    double duration_s;
    double avg_fps;
    uint64_t shown_frames;
    uint64_t flipped_frames;
    uint64_t copied_frames;
    uint64_t long_frames;
    double long_frame_pct;
    double long_frame_threshold_ms;
    uint64_t gpu_retire_irq;
    uint64_t gpu_retire_polled;
    BaldurDist frame_ms;
    BaldurDist submit_to_program_ms;
    BaldurDist gpu_render_ms;
    BaldurDist fence_wait_ms;
    BaldurDist fence_to_flip_ms;
    BaldurDist flip_latch_ms;
    BaldurDist dpu_latch_us;
    BaldurDist program_to_shown_ms;
    BaldurDist submit_to_shown_ms;
    BaldurDist gpu_freq_mhz;
    double gpu_avg_busy_permille;
    uint64_t gpu_freq_samples;
} BaldurTraceSummary;

static int baldurCmpDouble(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static inline void baldurComputeDist(double *vals, size_t n, BaldurDist *out) {
    memset(out, 0, sizeof(*out));
    out->n = n;
    if (!n) return;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += vals[i];
    qsort(vals, n, sizeof(double), baldurCmpDouble);
    out->min_v = vals[0];
    out->max_v = vals[n - 1];
    out->mean = sum / (double)n;
    out->p50 = vals[(size_t)((n - 1) * 0.50)];
    out->p95 = vals[(size_t)((n - 1) * 0.95)];
    out->p99 = vals[(size_t)((n - 1) * 0.99)];
}

static inline double baldurTicksToMs(uint64_t dt, uint32_t numer, uint32_t denom) {
    if (!denom) return 0.0;
    return ((double)dt * (double)numer) / ((double)denom * 1e6);
}

static int baldurCmpEntryTime(const void *a, const void *b) {
    uint64_t ta = ((const BaldurTraceEntry *)a)->t;
    uint64_t tb = ((const BaldurTraceEntry *)b)->t;
    return (ta > tb) - (ta < tb);
}

// Extract valid entries in chronological order from a raw sysctl/file buffer (BaldurTraceHeader + slots).
// Returns 0 on success (caller frees *out_entries), non-zero on invalid header or allocation failure.
static inline int baldurTraceDecode(const uint8_t *buf, size_t len, BaldurTraceHeader *hdr_out,
                            BaldurTraceEntry **out_entries, size_t *out_count, int *out_wrapped) {
    *out_entries = NULL;
    *out_count = 0;
    if (out_wrapped) *out_wrapped = 0;
    if (!buf || len < sizeof(BaldurTraceHeader)) return -1;
    BaldurTraceHeader h;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != BALDUR_TRACE_MAGIC || h.version != BALDUR_TRACE_VERSION ||
        h.entryBytes != sizeof(BaldurTraceEntry)) {
        return -2;
    }
    if (hdr_out) *hdr_out = h;
    if (h.capacity == 0 || h.next == 0) return 0;
    size_t need = sizeof(BaldurTraceHeader) + (size_t)h.capacity * sizeof(BaldurTraceEntry);
    if (len < need) return -3;
    const BaldurTraceEntry *slots = (const BaldurTraceEntry *)(buf + sizeof(BaldurTraceHeader));
    size_t count = h.next < (uint64_t)h.capacity ? (size_t)h.next : (size_t)h.capacity;
    int wrapped = h.next > (uint64_t)h.capacity;
    if (out_wrapped) *out_wrapped = wrapped;
    BaldurTraceEntry *arr = (BaldurTraceEntry *)malloc(count * sizeof(BaldurTraceEntry));
    if (!arr) return -4;
    size_t k = 0;
    if (!wrapped) {
        for (size_t i = 0; i < count; ++i) {
            if (slots[i].kind != 0) arr[k++] = slots[i];
        }
    } else {
        size_t start = (size_t)(h.next % (uint64_t)h.capacity);
        for (size_t i = 0; i < count; ++i) {
            BaldurTraceEntry e = slots[(start + i) % (size_t)h.capacity];
            if (e.kind != 0) arr[k++] = e;
        }
    }
    if (k > 1) qsort(arr, k, sizeof(BaldurTraceEntry), baldurCmpEntryTime);
    *out_entries = arr;
    *out_count = k;
    return 0;
}

// Find the first kBaldurTraceShown (and optionally first kBaldurTraceSwapSubmit) strictly after start_abs.
// Returns 1 if a shown event was found, 0 otherwise.
static inline int baldurTraceFindFirstShown(const BaldurTraceEntry *disp, size_t n_disp, uint64_t start_abs,
                                    uint64_t *shown_abs, uint64_t *submit_abs) {
    if (shown_abs) *shown_abs = 0;
    if (submit_abs) *submit_abs = 0;
    int got_submit = 0;
    for (size_t i = 0; i < n_disp; ++i) {
        if (disp[i].t <= start_abs) continue;
        if (!got_submit && disp[i].kind == kBaldurTraceSwapSubmit) {
            if (submit_abs) *submit_abs = disp[i].t;
            got_submit = 1;
        }
        if (disp[i].kind == kBaldurTraceShown) {
            if (shown_abs) *shown_abs = disp[i].t;
            return 1;
        }
    }
    return 0;
}

typedef struct BaldurVec {
    double *data;
    size_t len, cap;
} BaldurVec;

static inline int baldurVecPush(BaldurVec *v, double x) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        double *nd = (double *)realloc(v->data, ncap * sizeof(double));
        if (!nd) return -1;
        v->data = nd;
        v->cap = ncap;
    }
    v->data[v->len++] = x;
    return 0;
}

static inline void baldurVecFree(BaldurVec *v) {
    free(v->data);
    v->data = NULL;
    v->len = v->cap = 0;
}

typedef struct BaldurSwapRec {
    uint32_t swap_id;
    uint64_t submit_t;
    int valid;
} BaldurSwapRec;

typedef struct BaldurContentRec {
    uint32_t content;
    uint32_t fence;
    uint64_t submit_t;
    uint64_t program_t;
    uint64_t fence_done_t;
    uint64_t flip_req_t;
    uint64_t flip_done_t;
    uint32_t latch_us;
    int has_submit, has_program, has_fence_done, has_flip_req, has_flip_done, has_latch_us;
} BaldurContentRec;

// Analyze decoded GPU and display trace entries into a per-frame latency summary.
// refresh_hz defaults to 120.0 if <= 0; long frames are intervals strictly > 2 refresh periods.
static inline int baldurTraceAnalyzeEntries(const BaldurTraceEntry *gpu, size_t n_gpu, int gpu_wrapped,
                                    const BaldurTraceEntry *disp, size_t n_disp, int disp_wrapped,
                                    uint32_t numer, uint32_t denom, double refresh_hz,
                                    BaldurTraceSummary *out) {
    memset(out, 0, sizeof(*out));
    out->gpu_events = n_gpu;
    out->display_events = n_disp;
    out->gpu_wrapped = gpu_wrapped;
    out->display_wrapped = disp_wrapped;
    if (refresh_hz <= 0.0) refresh_hz = 120.0;
    out->long_frame_threshold_ms = (2000.0 / refresh_hz);

    BaldurVec v_frame = {0}, v_s2p = {0}, v_gpu = {0}, v_fwait = {0};
    BaldurVec v_f2f = {0}, v_flip = {0}, v_latch_us = {0}, v_p2s = {0}, v_s2s = {0}, v_gfreq = {0};

    // Index GPU submits and retires (arrays are sorted by time).
    size_t n_sub = 0, n_ret = 0;
    for (size_t i = 0; i < n_gpu; ++i) {
        if (gpu[i].kind == kBaldurTraceGpuSubmit) ++n_sub;
        else if (gpu[i].kind == kBaldurTraceGpuRetire) {
            ++n_ret;
            if (gpu[i].c) ++out->gpu_retire_polled; else ++out->gpu_retire_irq;
        } else if (gpu[i].kind == kBaldurTraceGpuFreq) {
            baldurVecPush(&v_gfreq, (double)gpu[i].a);
            if ((gpu[i].c & (1u << 16)) == 0) {
                out->gpu_avg_busy_permille += (double)gpu[i].b;
                ++out->gpu_freq_samples;
            }
        }
    }
    if (out->gpu_freq_samples) out->gpu_avg_busy_permille /= (double)out->gpu_freq_samples;

    // Build compact tables of GPU submits and retires for fence matching.
    typedef struct { uint32_t fence; uint64_t t; } GpuSub;
    typedef struct { uint32_t done, prev; uint64_t t; } GpuRet;
    GpuSub *subs = n_sub ? (GpuSub *)malloc(n_sub * sizeof(GpuSub)) : NULL;
    GpuRet *rets = n_ret ? (GpuRet *)malloc(n_ret * sizeof(GpuRet)) : NULL;
    if ((n_sub && !subs) || (n_ret && !rets)) {
        free(subs); free(rets);
        baldurVecFree(&v_gfreq);
        return -1;
    }
    size_t si = 0, ri = 0;
    for (size_t i = 0; i < n_gpu; ++i) {
        if (gpu[i].kind == kBaldurTraceGpuSubmit) { subs[si].fence = gpu[i].a; subs[si].t = gpu[i].t; ++si; }
        else if (gpu[i].kind == kBaldurTraceGpuRetire) {
            rets[ri].done = gpu[i].a; rets[ri].prev = gpu[i].b; rets[ri].t = gpu[i].t; ++ri;
        }
    }

    enum { kSwapSlots = 64, kContentSlots = 64 };
    BaldurSwapRec swaps[kSwapSlots];
    BaldurContentRec contents[kContentSlots];
    memset(swaps, 0, sizeof(swaps));
    memset(contents, 0, sizeof(contents));
    size_t swap_cursor = 0, content_cursor = 0;

    uint64_t first_shown_t = 0, last_shown_t = 0;
    for (size_t i = 0; i < n_disp; ++i) {
        const BaldurTraceEntry *e = &disp[i];
        if (e->kind == kBaldurTraceSwapSubmit) {
            swaps[swap_cursor].swap_id = e->a;
            swaps[swap_cursor].submit_t = e->t;
            swaps[swap_cursor].valid = 1;
            swap_cursor = (swap_cursor + 1) % kSwapSlots;
        } else if (e->kind == kBaldurTraceSwapProgram) {
            uint64_t sub_t = 0;
            int has_sub = 0;
            // Find the newest matching swap_id submitted at or before program time.
            for (size_t j = 0; j < kSwapSlots; ++j) {
                size_t idx = (swap_cursor + kSwapSlots - 1 - j) % kSwapSlots;
                if (swaps[idx].valid && swaps[idx].swap_id == e->a && swaps[idx].submit_t <= e->t) {
                    sub_t = swaps[idx].submit_t;
                    has_sub = 1;
                    break;
                }
            }
            BaldurContentRec *c = &contents[content_cursor];
            memset(c, 0, sizeof(*c));
            c->content = e->c;
            c->fence = e->b;
            c->program_t = e->t;
            c->has_program = 1;
            if (has_sub) { c->submit_t = sub_t; c->has_submit = 1; }
            content_cursor = (content_cursor + 1) % kContentSlots;
        } else if (e->kind == kBaldurTraceFenceDone || e->kind == kBaldurTraceFlipRequest ||
                   e->kind == kBaldurTraceFlipDone || e->kind == kBaldurTraceShown) {
            BaldurContentRec *c = NULL;
            for (size_t j = 0; j < kContentSlots; ++j) {
                size_t idx = (content_cursor + kContentSlots - 1 - j) % kContentSlots;
                if (contents[idx].has_program && contents[idx].content == e->a) {
                    c = &contents[idx];
                    break;
                }
            }
            if (e->kind == kBaldurTraceFenceDone && c && !c->has_fence_done && e->t >= c->program_t) {
                c->fence_done_t = e->t;
                c->has_fence_done = 1;
            } else if (e->kind == kBaldurTraceFlipRequest && c) {
                c->flip_req_t = e->t;
                c->has_flip_req = 1;
            } else if (e->kind == kBaldurTraceFlipDone && c) {
                c->flip_done_t = e->t;
                c->has_flip_done = 1;
                if (e->b & (1u << 16)) {
                    c->latch_us = e->c;
                    c->has_latch_us = 1;
                }
            } else if (e->kind == kBaldurTraceShown) {
                ++out->shown_frames;
                if (e->b) ++out->flipped_frames; else ++out->copied_frames;
                if (last_shown_t && e->t >= last_shown_t) {
                    double dt_ms = baldurTicksToMs(e->t - last_shown_t, numer, denom);
                    baldurVecPush(&v_frame, dt_ms);
                    if (dt_ms > out->long_frame_threshold_ms) ++out->long_frames;
                }
                if (!first_shown_t) first_shown_t = e->t;
                last_shown_t = e->t;
                if (c) {
                    if (c->has_submit && c->program_t >= c->submit_t)
                        baldurVecPush(&v_s2p, baldurTicksToMs(c->program_t - c->submit_t, numer, denom));
                    if (c->has_fence_done && c->fence_done_t >= c->program_t)
                        baldurVecPush(&v_fwait, baldurTicksToMs(c->fence_done_t - c->program_t, numer, denom));
                    if (c->has_fence_done && c->has_flip_req && c->flip_req_t >= c->fence_done_t)
                        baldurVecPush(&v_f2f, baldurTicksToMs(c->flip_req_t - c->fence_done_t, numer, denom));
                    if (c->has_flip_req && c->has_flip_done && c->flip_done_t >= c->flip_req_t)
                        baldurVecPush(&v_flip, baldurTicksToMs(c->flip_done_t - c->flip_req_t, numer, denom));
                    if (c->has_latch_us)
                        baldurVecPush(&v_latch_us, (double)c->latch_us);
                    if (e->t >= c->program_t)
                        baldurVecPush(&v_p2s, baldurTicksToMs(e->t - c->program_t, numer, denom));
                    if (c->has_submit && e->t >= c->submit_t)
                        baldurVecPush(&v_s2s, baldurTicksToMs(e->t - c->submit_t, numer, denom));
                    if (c->fence != 0 && n_sub && n_ret) {
                        // Match GPU submit for c->fence (latest submit <= shown time) and earliest retire covering it.
                        uint64_t gsub_t = 0;
                        int found_sub = 0;
                        for (size_t s = n_sub; s > 0; --s) {
                            if (subs[s - 1].fence == c->fence && subs[s - 1].t <= e->t) {
                                gsub_t = subs[s - 1].t;
                                found_sub = 1;
                                break;
                            }
                        }
                        if (found_sub) {
                            for (size_t r = 0; r < n_ret; ++r) {
                                if (rets[r].t >= gsub_t && (int32_t)(rets[r].done - c->fence) >= 0) {
                                    baldurVecPush(&v_gpu, baldurTicksToMs(rets[r].t - gsub_t, numer, denom));
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (out->shown_frames >= 2 && last_shown_t > first_shown_t) {
        out->duration_s = baldurTicksToMs(last_shown_t - first_shown_t, numer, denom) / 1000.0;
        if (out->duration_s > 0.0) out->avg_fps = (double)(out->shown_frames - 1) / out->duration_s;
    }
    if (v_frame.len > 0) out->long_frame_pct = 100.0 * (double)out->long_frames / (double)v_frame.len;

    baldurComputeDist(v_frame.data, v_frame.len, &out->frame_ms);
    baldurComputeDist(v_s2p.data, v_s2p.len, &out->submit_to_program_ms);
    baldurComputeDist(v_gpu.data, v_gpu.len, &out->gpu_render_ms);
    baldurComputeDist(v_fwait.data, v_fwait.len, &out->fence_wait_ms);
    baldurComputeDist(v_f2f.data, v_f2f.len, &out->fence_to_flip_ms);
    baldurComputeDist(v_flip.data, v_flip.len, &out->flip_latch_ms);
    baldurComputeDist(v_latch_us.data, v_latch_us.len, &out->dpu_latch_us);
    baldurComputeDist(v_p2s.data, v_p2s.len, &out->program_to_shown_ms);
    baldurComputeDist(v_s2s.data, v_s2s.len, &out->submit_to_shown_ms);
    baldurComputeDist(v_gfreq.data, v_gfreq.len, &out->gpu_freq_mhz);

    free(subs); free(rets);
    baldurVecFree(&v_frame); baldurVecFree(&v_s2p); baldurVecFree(&v_gpu); baldurVecFree(&v_fwait);
    baldurVecFree(&v_f2f); baldurVecFree(&v_flip); baldurVecFree(&v_latch_us);
    baldurVecFree(&v_p2s); baldurVecFree(&v_s2s); baldurVecFree(&v_gfreq);
    return 0;
}

static inline void baldurPrintDistJson(FILE *fp, const char *name, const BaldurDist *d, int comma) {
    fprintf(fp, "  \"%s\": {\"n\": %zu, \"min\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f}%s\n",
            name, d->n, d->min_v, d->p50, d->p95, d->p99, d->max_v, d->mean, comma ? "," : "");
}

static inline void baldurPrintTraceSummaryJson(FILE *fp, const BaldurTraceSummary *s) {
    fprintf(fp, "{\n");
    fprintf(fp, "  \"gpu_events\": %llu, \"gpu_wrapped\": %d,\n",
            (unsigned long long)s->gpu_events, s->gpu_wrapped);
    fprintf(fp, "  \"display_events\": %llu, \"display_wrapped\": %d,\n",
            (unsigned long long)s->display_events, s->display_wrapped);
    fprintf(fp, "  \"duration_s\": %.6f, \"avg_fps\": %.3f,\n", s->duration_s, s->avg_fps);
    fprintf(fp, "  \"shown_frames\": %llu, \"flipped_frames\": %llu, \"copied_frames\": %llu,\n",
            (unsigned long long)s->shown_frames, (unsigned long long)s->flipped_frames, (unsigned long long)s->copied_frames);
    fprintf(fp, "  \"long_frames\": %llu, \"long_frame_pct\": %.3f, \"long_frame_threshold_ms\": %.3f,\n",
            (unsigned long long)s->long_frames, s->long_frame_pct, s->long_frame_threshold_ms);
    fprintf(fp, "  \"gpu_retire_irq\": %llu, \"gpu_retire_polled\": %llu,\n",
            (unsigned long long)s->gpu_retire_irq, (unsigned long long)s->gpu_retire_polled);
    fprintf(fp, "  \"gpu_avg_busy_permille\": %.1f, \"gpu_freq_samples\": %llu,\n",
            s->gpu_avg_busy_permille, (unsigned long long)s->gpu_freq_samples);
    baldurPrintDistJson(fp, "frame_ms", &s->frame_ms, 1);
    baldurPrintDistJson(fp, "submit_to_program_ms", &s->submit_to_program_ms, 1);
    baldurPrintDistJson(fp, "gpu_render_ms", &s->gpu_render_ms, 1);
    baldurPrintDistJson(fp, "fence_wait_ms", &s->fence_wait_ms, 1);
    baldurPrintDistJson(fp, "fence_to_flip_ms", &s->fence_to_flip_ms, 1);
    baldurPrintDistJson(fp, "flip_latch_ms", &s->flip_latch_ms, 1);
    baldurPrintDistJson(fp, "dpu_latch_us", &s->dpu_latch_us, 1);
    baldurPrintDistJson(fp, "program_to_shown_ms", &s->program_to_shown_ms, 1);
    baldurPrintDistJson(fp, "submit_to_shown_ms", &s->submit_to_shown_ms, 1);
    baldurPrintDistJson(fp, "gpu_freq_mhz", &s->gpu_freq_mhz, 0);
    fprintf(fp, "}\n");
}

#endif
