/**
 * @file    engine/sincos_native.h
 * @brief   The arithmetic of bdSinCos (fast_math.cpp) for native callers.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cfloat>
#include <climits>
#include <cmath>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <rex/types.h>

namespace bd::engine::sincos {

constexpr u32 kPiBits = 0x40490FDB;      // rlwimi of 0x01243F6D: pi, x's sign

struct Constants {
  float invTwoPi, twoPi, lead;
  // Big-endian element order: e[0] is the first float in memory.
  float k11[4], k10[4], k9[4], k8[4], k7[4], k6[4];
#if defined(__aarch64__)
  // The same in lane order (lane i = element 3 - i).
  float32x4_t q11, q10, q9, q8, q7, q6;
#endif
};

// The vector part runs with denormals flushed to zero (the original turns
// the flush mode on around it): inputs and results of each operation.
inline float FZ(float v) {
  return std::fabs(v) < FLT_MIN ? std::copysign(0.0f, v) : v;
}
inline float MulZ(float a, float b) { return FZ(FZ(a) * FZ(b)); }
#if defined(__aarch64__)
inline float32x4_t FZ4(float32x4_t v) {
  // |v| < FLT_MIN is false for a NaN, which stays as it is.
  const uint32x4_t tiny = vcaltq_f32(v, vdupq_n_f32(FLT_MIN));
  const float32x4_t signed_zero = vreinterpretq_f32_u32(
      vandq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x80000000u)));
  return vbslq_f32(tiny, signed_zero, v);
}
#endif
inline float AddZ(float a, float b) { return FZ(FZ(a) + FZ(b)); }

// vmsum4fp128 as the recompiled code runs it (simde_mm_dp_ps 0xFF: a lane
// product, then vaddvq_f32 over the lanes). The lanes hold the elements in
// reverse (lane i = element 3 - i), and the sum is (l0 + l1) + (l2 + l3).
inline float Dot(const float a[4], const float b[4]) {
  const float p0 = MulZ(a[3], b[3]), p1 = MulZ(a[2], b[2]);
  const float p2 = MulZ(a[1], b[1]), p3 = MulZ(a[0], b[0]);
  return AddZ(AddZ(p0, p1), AddZ(p2, p3));
}

inline void Mul(float out[4], const float a[4], float s) {
  for (int i = 0; i < 4; ++i)
    out[i] = MulZ(a[i], s);
}

inline float AddF(float a, float b) {
  return float(double(a) + double(b));
}

inline void NativeSinCos(const Constants *k, double x, float &sin_v, float &cos_v) {
  // stfs f1; rlwimi: pi carrying the sign of (float)x.
  u32 sign_bits;
  const float xf = float(x);
  std::memcpy(&sign_bits, &xf, 4);
  const u32 h_bits = (sign_bits & 0x80000000u) | kPiBits;
  float h;
  std::memcpy(&h, &h_bits, 4);

  // fadds, fmuls, fctiwz, fcfid + frsp, fnmsubs.
  const float f12 = float(double(h) + x);
  const double scaled = double(float(double(f12) * double(k->invTwoPi)));
  i32 n;
  if (std::isnan(scaled))
    n = INT_MIN;
  else if (scaled >= double(INT_MAX))
    n = INT_MAX;
  else if (scaled <= double(INT_MIN))
    n = INT_MIN;
  else
    n = i32(scaled); // truncation toward zero
  const float nf = float(double(n));
  const float r = float(-std::fma(double(nf), double(k->twoPi), -x));
  const float r2 = float(double(r) * double(r));
  const float r3 = float(double(r2) * double(r));

  // The vector part: v13 = {lead, r, r^2, r^3}.
#if defined(__aarch64__)
  // NEON, lanes as the recompiled code holds them (lane i = element 3 - i),
  // products flushed like the original's flush mode does (vector compare and
  // select: no FPCR write), dot products summed by vaddvq_f32 as simde does.
  const float32x4_t v13 = FZ4(float32x4_t{r3, r2, r, k->lead});
  const float32x4_t v0 = FZ4(vmulq_f32(v13, v13));
  const float32x4_t v12 = FZ4(vmulq_f32(v0, vdupq_laneq_f32(v13, 2)));
  const float d13 = vaddvq_f32(FZ4(vmulq_f32(v0, k->q11)));    // -64
  const float d11 = vaddvq_f32(FZ4(vmulq_f32(v12, k->q10)));   // -16
  const float32x4_t sv =
      FZ4(vmulq_f32(vdupq_laneq_f32(v0, 0), vdupq_laneq_f32(v13, 1)));
  const float32x4_t v0b = FZ4(vmulq_f32(v0, sv));
  const float32x4_t v12b = FZ4(vmulq_f32(v12, sv));
  const float32x4_t v11b = FZ4(vmulq_f32(v0b, sv));
  const float32x4_t v13b = FZ4(vmulq_f32(v12b, sv));
  const float d0 = vaddvq_f32(FZ4(vmulq_f32(v0b, k->q9)));     // -80
  const float d12 = vaddvq_f32(FZ4(vmulq_f32(v12b, k->q8)));   // -48
  const float d13b = vaddvq_f32(FZ4(vmulq_f32(v13b, k->q6)));  // -32
  const float d0b = vaddvq_f32(FZ4(vmulq_f32(v11b, k->q7)));   // -96
#else
  const float v13[4] = {k->lead, r, r2, r3};
  float v0[4], v12[4];
  for (int i = 0; i < 4; ++i)
    v0[i] = MulZ(v13[i], v13[i]);
  Mul(v12, v0, v13[1]);                  // vspltw v13,1: r
  const float d13 = Dot(v0, k->k11);     // stored at -64
  const float d11 = Dot(v12, k->k10);    // stored at -16
  const float s = MulZ(v0[3], v13[2]);   // vspltw v0,3 * vspltw v13,2
  float v0b[4], v12b[4], v11b[4], v13b[4];
  Mul(v0b, v0, s);
  Mul(v12b, v12, s);
  Mul(v11b, v0b, s);
  const float d0 = Dot(v0b, k->k9);      // -80
  Mul(v13b, v12b, s);
  const float d12 = Dot(v12b, k->k8);    // -48
  const float d13b = Dot(v13b, k->k6);   // -32
  const float d0b = Dot(v11b, k->k7);    // -96

#endif

  cos_v = AddF(AddF(d0b, d0), d13);
  sin_v = AddF(AddF(d13b, d12), d11);
}

// The constants once bdSinCos has checked its native against the game's code
// (its first call); null before, and when they differ or bd_native_sincos is
// off.
const Constants *Checked();

} // namespace bd::engine::sincos
