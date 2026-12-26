// baldur_gpu_bench.m — Adreno 840v2 Metal compute stress with adjustable duty cycle (light/mid/full)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        int secs = (argc > 1) ? atoi(argv[1]) : 10;
        int sleep_ms = (argc > 2) ? atoi(argv[2]) : 0;   // 0=full, 8=mid, 25=light
        int inner_loops = (argc > 3) ? atoi(argv[3]) : 512;

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No Metal device\n"); return 1; }

        NSString *src = [NSString stringWithFormat:
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"kernel void fma_stress(device float4 *buf [[buffer(0)]], uint id [[thread_position_in_grid]]) {\n"
            @"  float4 a = float4(1.0001f + float(id & 255) * 0.0001f, 1.0002f, 1.0003f, 1.0004f);\n"
            @"  float4 b = float4(0.9999f, 0.9998f, 0.9997f, 0.9996f);\n"
            @"  float4 c = float4(0.0001f, 0.0002f, 0.0003f, 0.0004f);\n"
            @"  for (int i = 0; i < %d; i++) {\n"
            @"    a = fma(a, b, c); a = fma(a, b, c); a = fma(a, b, c); a = fma(a, b, c);\n"
            @"  }\n"
            @"  buf[id] = a;\n"
            @"}\n", inner_loops];

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "Metal compile err: %s\n", [[err localizedDescription] UTF8String]); return 2; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"fma_stress"];
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) { fprintf(stderr, "PSO err: %s\n", [[err localizedDescription] UTF8String]); return 3; }

        const NSUInteger nElem = 262144; // 256K float4 = 4 MiB
        id<MTLBuffer> buf = [dev newBufferWithLength:nElem * 16 options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSUInteger tg = pso.maxTotalThreadsPerThreadgroup;
        if (tg > 256) tg = 256;

        double t0 = now_sec(), t_end = t0 + secs;
        uint64_t dispatches = 0;
        while (now_sec() < t_end) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(nElem, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "GPU cmd err: %ld\n", (long)cb.status);
                return 4;
            }
            dispatches++;
            if (sleep_ms > 0) usleep((useconds_t)sleep_ms * 1000U);
        }
        double dt = now_sec() - t0;
        // nElem * inner_loops * 4 fmas * 4 lanes * 2 flops
        double flops = (double)dispatches * (double)nElem * (double)inner_loops * 32.0;
        printf("GPU_BENCH dev=\"%s\" secs=%.2f sleep_ms=%d dispatches=%llu gflops=%.1f\n",
               [[dev name] UTF8String], dt, sleep_ms, (unsigned long long)dispatches, flops / dt / 1e9);
        return 0;
    }
}
