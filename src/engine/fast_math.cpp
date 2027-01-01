/**
 * @file    engine/fast_math.cpp
 * @brief   Native versions of the game's math helpers that the profile shows
 *          on the Main Thread, with the same arithmetic as the recompiled
 *          code (same operations, same order, same roundings).
 *
 * bdSinCos (0x82168610) was ~8% of the Main Thread in the slow field scenes:
 * the recompiled body keeps its VMX polynomial in emulated vector registers,
 * goes through the guest stack nine times and switches the denormal flush
 * mode twice per call (two writes of a system register).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include <atomic>
#include <climits>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/types.h>

#include "core/memory_helpers.h"
#include "engine/sincos_native.h"

REXCVAR_DEFINE_BOOL(bd_native_sincos, true, "Switch",
                    "bdSinCos (the game's sine/cosine) as native code with "
                    "the same arithmetic; false runs the recompiled function.");

namespace {

// Guest constants bdSinCos reads (big-endian, in the XEX's read-only data).
constexpr u32 kInvTwoPiVa = 0x8208EA50;  // lis -32247, -5552
constexpr u32 kTwoPiVa = 0x8205E324;     // lis -32250, -7388
constexpr u32 kLeadVa = 0x820551AC;      // lis -32251, 20908: element 0
// The six coefficient vectors (lvx128 v11, v10, v9, v8, v7, v6).
constexpr u32 kCoefVa[6] = {0x820658B0, 0x82065880, 0x820658C0,
                            0x82065890, 0x820658D0, 0x820658A0};

using namespace bd::engine::sincos;

bool LoadConstants(Constants &c) {
  auto f = [](u32 va, float &out) {
    const auto *p = bd::mem::at<const be_u32>(va);
    if (!p)
      return false;
    const u32 bits = *p;
    std::memcpy(&out, &bits, 4);
    return true;
  };
  float *vec[6] = {c.k11, c.k10, c.k9, c.k8, c.k7, c.k6};
  bool ok = f(kInvTwoPiVa, c.invTwoPi) && f(kTwoPiVa, c.twoPi) &&
            f(kLeadVa, c.lead);
  for (int v = 0; v < 6 && ok; ++v)
    for (int e = 0; e < 4 && ok; ++e)
      ok = f(kCoefVa[v] + 4 * e, vec[v][e]);
#if defined(__aarch64__)
  float32x4_t *q[6] = {&c.q11, &c.q10, &c.q9, &c.q8, &c.q7, &c.q6};
  for (int v = 0; v < 6; ++v)
    *q[v] = float32x4_t{vec[v][3], vec[v][2], vec[v][1], vec[v][0]};
#endif
  return ok;
}

const Constants *GetConstants() {
  static Constants c;
  static const bool ok = LoadConstants(c);
  return ok ? &c : nullptr;
}

} // namespace

REX_EXTERN(__imp__bdSinCos);

namespace {

// Once, on the first call: the native against the recompiled function over
// a sweep of angles, bit for bit. Any difference and the native stays off.
bool SelfTest(PPCContext &ctx, u8 *base, const Constants *k) {
  PPCContext t = ctx;
  t.r1.u64 = (ctx.r1.u32 - 0x400) & ~0xFull; // below the caller's frame
  const u32 out_sin = ctx.r1.u32 - 0x200, out_cos = ctx.r1.u32 - 0x1F0;
  u32 tested = 0, differ = 0;
  for (i32 i = -40000; i <= 40000; ++i) {
    const float angle = float(i) * 0.000785398163f * 3.0f; // about +-94 rad
    PPCContext c = t;
    c.f1.f64 = double(angle);
    c.r3.u64 = out_sin;
    c.r4.u64 = out_cos;
    __imp__bdSinCos(c, base);
    const u32 ref_sin = bd::mem::load<u32>(out_sin);
    const u32 ref_cos = bd::mem::load<u32>(out_cos);
    float s, co;
    NativeSinCos(k, double(angle), s, co);
    u32 ns, nc;
    std::memcpy(&ns, &s, 4);
    std::memcpy(&nc, &co, 4);
    ++tested;
    if (ns != ref_sin || nc != ref_cos) {
      if (differ < 4)
        std::fprintf(stderr,
                     "[fast-math] bdSinCos(%.9g): native %08X %08X, game "
                     "%08X %08X\n",
                     double(angle), ns, nc, ref_sin, ref_cos);
      ++differ;
    }
  }
  ctx.fpscr.disableFlushMode();
  std::fprintf(stderr, "[fast-math] bdSinCos native: %u of %u angles differ "
               "from the game's: %s\n",
               differ, tested, differ ? "kept off" : "on");
  return differ == 0;
}

} // namespace

namespace {
// Set once the native is checked and on: the hot path reads this one pointer
// (three function-local statics were three acquire loads a call; bdSinCos is
// called about three times per animated bone, 8% of the castle street's Main
// Thread in the 2026-11-13 profile).
std::atomic<const Constants *> g_sincos{nullptr};

bool SinCosReady(PPCContext &ctx, uint8_t *base) {
  static const bool ok = [&] {
    const Constants *k = REXCVAR_GET(bd_native_sincos) ? GetConstants() : nullptr;
    const bool good = k && SelfTest(ctx, base, k);
    if (good)
      g_sincos.store(k, std::memory_order_release);
    return good;
  }();
  return ok;
}
} // namespace

const bd::engine::sincos::Constants *bd::engine::sincos::Checked() {
  return g_sincos.load(std::memory_order_acquire);
}

// bdSinCos(float *sin_out = r3, float *cos_out = r4, float angle = f1).
REX_HOOK_RAW(bdSinCos) {
  const Constants *k = g_sincos.load(std::memory_order_acquire);
  if (!k) [[unlikely]] {
    if (!SinCosReady(ctx, base)) {
      __imp__bdSinCos(ctx, base);
      return;
    }
    k = g_sincos.load(std::memory_order_acquire);
  }
  // The flush mode the original leaves on return (it turns flushing off on
  // entry and again at the end).
  ctx.fpscr.disableFlushMode();
  float sin_v, cos_v;
  NativeSinCos(k, ctx.f1.f64, sin_v, cos_v);
  u32 bits;
  std::memcpy(&bits, &cos_v, 4);
  bits = __builtin_bswap32(bits);
  std::memcpy(base + ctx.r4.u32, &bits, 4);
  std::memcpy(&bits, &sin_v, 4);
  bits = __builtin_bswap32(bits);
  std::memcpy(base + ctx.r3.u32, &bits, 4);
}
