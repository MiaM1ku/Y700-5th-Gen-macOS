// SPDX-License-Identifier: BSD-2-Clause-Patent
// RAW10 (MIPI packed) 2 x 2 binning: each output pixel is the mean of the four pixels of its colour in a 4 x 4 block, so the Bayer
// order stays. width is a multiple of 8, height of 4.
#pragma once
#include <stdint.h>

namespace sm8750camera {

inline void binRaw10(const uint8_t *src, uint32_t width, uint32_t height, uint32_t srcStride, uint8_t *dst, uint32_t dstStride)
{
  for (uint32_t y = 0; y < height / 2; ++y) {
    const uint8_t *a = src + uint64_t((y / 2) * 4 + (y & 1u)) * srcStride, *b = a + 2ull * srcStride;
    uint8_t *out = dst + uint64_t(y) * dstStride;
    for (uint32_t x = 0; x < width; x += 8, a += 10, b += 10, out += 5) {
      uint32_t low = 0;
      for (unsigned g = 0; g < 2; ++g) {
        const uint8_t *p = a + 5 * g, *q = b + 5 * g;
        for (unsigned c = 0; c < 2; ++c) {
          const uint32_t high = uint32_t(p[c]) + p[c + 2] + q[c] + q[c + 2];
          const uint32_t lp = p[4] >> (2 * c), lq = q[4] >> (2 * c);
          const uint32_t v = (high * 4 + (lp & 3u) + ((lp >> 4) & 3u) + (lq & 3u) + ((lq >> 4) & 3u) + 2) >> 2;
          out[2 * g + c] = uint8_t(v >> 2);
          low |= (v & 3u) << (2 * (2 * g + c));
        }
      }
      out[4] = uint8_t(low);
    }
  }
}

}  // namespace sm8750camera
