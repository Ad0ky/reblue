/**
 * @file    gpu/texture_alpha.h
 * @brief   Whether every texel of a compressed image is fully opaque.
 *
 * For the solid draws of depth_first.h and the count of draws that cover what is
 * behind them ([gpu-hidden-by], bd_gpu_profile 2). Exact on the blocks: a block counts as opaque only when
 * the alpha of all its sixteen texels decodes to 255.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstring>

#include <rex/types.h>

namespace bd::gpu {

enum class BlockAlpha { kNone, kBC1, kBC2, kBC3 };

// One block as the GPU reads it (little-endian).
inline bool BlockIsOpaque(BlockAlpha kind, const u8 *block) {
  switch (kind) {
  case BlockAlpha::kBC1: {
    const u32 c0 = block[0] | u32(block[1]) << 8;
    const u32 c1 = block[2] | u32(block[3]) << 8;
    if (c0 > c1)
      return true;
    // Three colours: index 3 is transparent.
    u32 indices;
    std::memcpy(&indices, block + 4, 4);
    return (indices & (indices >> 1) & 0x55555555u) == 0;
  }
  case BlockAlpha::kBC2: {
    u64 alpha;
    std::memcpy(&alpha, block, 8);
    return alpha == ~0ull;
  }
  case BlockAlpha::kBC3: {
    const u32 a0 = block[0], a1 = block[1];
    if (a0 == 255 && a1 == 255) { // six between, or 0 (6) and 255 (7)
      u64 bits = 0;
      std::memcpy(&bits, block + 2, 6);
      // No index 6: sixteen 3-bit fields at once.
      return (~bits & (bits >> 1) & (bits >> 2) & 0x249249249249ull) == 0;
    }
    u32 palette[8] = {a0, a1};
    if (a0 > a1) {
      for (u32 i = 1; i < 7; ++i)
        palette[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
      for (u32 i = 1; i < 5; ++i)
        palette[i + 1] = ((5 - i) * a0 + i * a1) / 5;
      palette[6] = 0;
      palette[7] = 255;
    }
    u64 bits = 0;
    std::memcpy(&bits, block + 2, 6);
    for (int i = 0; i < 16; ++i)
      if (palette[(bits >> (3 * i)) & 7] != 255)
        return false;
    return true;
  }
  default:
    return false;
  }
}

inline bool ImageIsOpaque(BlockAlpha kind, const u8 *data, u32 row_bytes,
                          u32 blocks_wide, u32 blocks_high) {
  if (kind == BlockAlpha::kNone)
    return false;
  const u32 bytes = kind == BlockAlpha::kBC1 ? 8 : 16;
  for (u32 y = 0; y < blocks_high; ++y)
    for (u32 x = 0; x < blocks_wide; ++x)
      if (!BlockIsOpaque(kind, data + size_t(y) * row_bytes + x * bytes))
        return false;
  return true;
}

} // namespace bd::gpu
