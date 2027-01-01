/**
 * @file    engine/anim_pose.h
 * @brief   A clip's pose at a time, as native code (sub_82289888 with
 *          bdAnimKeyframeSample and all it calls, for clips of curves).
 *
 * The game walks the skeleton, finds each bone's track in the clip and
 * evaluates up to nine curves a bone (translation, three angles made into a
 * quaternion, scale) into 48 bytes a bone. Here the walk is done once for a
 * skeleton and clip (Plan): what each bone needs, with its keys copied together
 * in the order they are read. Sampling a plan reads no guest memory and keeps
 * no state, so two threads can do it at once. Same operations, order and
 * roundings as the game's: the same bytes.
 *
 * Header only: tools/switch/anim_pose_check runs it against the recompiled code.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cmath>
#include <cstring>
#include <vector>

#include <rex/types.h>

#include "engine/sincos_native.h"

#if defined(__aarch64__)

namespace bd::engine::pose {

constexpr u32 kBoneBytes = 48;
constexpr u32 kMaxBones = 512;

inline u16 Ld16(const u8 *base, u32 va) {
  u16 v;
  std::memcpy(&v, base + va, 2);
  return __builtin_bswap16(v);
}
inline u32 Ld32(const u8 *base, u32 va) {
  u32 v;
  std::memcpy(&v, base + va, 4);
  return __builtin_bswap32(v);
}
inline double LdF(const u8 *base, u32 va) {
  const u32 bits = Ld32(base, va);
  float f;
  std::memcpy(&f, &bits, 4);
  return double(f);
}
inline void Put32(u8 *p, u32 x) {
  x = __builtin_bswap32(x);
  std::memcpy(p, &x, 4);
}
inline void PutF(u8 *p, float f) {
  u32 bits;
  std::memcpy(&bits, &f, 4);
  Put32(p, bits);
}
inline double R(double v) { return double(float(v)); } // frsp, a single op

// The game's constants (read-only data of the XEX).
struct Constants {
  double zero, epsilon, one, minusTwo, three; // the curve code's
  double curveScale, angleScale, half, identity0, identity1, minTime;

  void Load(const u8 *base) {
    zero = LdF(base, 0x820012AC);
    const u64 e = u64(Ld32(base, 0x820536E8)) << 32 | Ld32(base, 0x820536EC);
    std::memcpy(&epsilon, &e, 8);
    one = LdF(base, 0x820012A8);
    three = LdF(base, 0x820019C0);
    minusTwo = LdF(base, 0x820019BC);
    curveScale = LdF(base, 0x8208EA6C);
    angleScale = LdF(base, 0x8208EA70);
    half = LdF(base, 0x82063D84);
    identity1 = LdF(base, 0x820551AC);
    identity0 = LdF(base, 0x82055230);
    minTime = identity0;
  }
};

inline double Half(u32 h) {
  const u32 bits = (h & 0x7C00) == 0
                       ? (h & 0x8000) << 16
                       : ((h & 0x8000) << 16) | (((h & 0x7C00) + 0x1C000) << 13) |
                             ((h & 0x03FF) << 13);
  float f;
  std::memcpy(&f, &bits, 4);
  return double(f);
}

struct Key {
  i16 time;
  u16 value; // an integer, or a half float
  float slope;
};

struct Curve {
  u32 first = 0; // in Plan::keys
  i32 count = 0; // 0: 'fixed' is its value at any time
  bool sorted = false; // times never decrease
  double fixed = 0.0;
};

inline double Value(u16 raw, bool half) {
  return half ? Half(raw) : R(double(i64(i16(raw))));
}

// sub_8272EC00: between two keys (a cubic Hermite segment). See NativeInterp
// in anim_curve.cpp, which leaves the registers too.
inline double Interpolate(const Constants &k, const Key &before,
                          const Key &after, bool half, double scale,
                          double time) {
  const i32 ta = after.time, tb = before.time;
  double f13 = R(R(double(ta)) * scale);
  double f0 = R(R(double(tb)) * scale);
  double f5 = Value(after.value, half), f7 = Value(before.value, half);
  double f6 = double(after.slope), f4 = double(before.slope);
  if (!half && ta - tb <= 1) { // an angle over the turn's end
    i32 a = i16(after.value), b = i16(before.value);
    if (a - b < -32768)
      a += 65536;
    if (a - b > 32768)
      b += 65536;
    f7 = R(double(b));
    f5 = R(double(a));
    f6 = R(R(f5 - f7) / R(f13 - f0));
    f4 = f6;
  }
  f13 = R(f13 - f0);
  f0 = R(time - f0);
  f13 = R(k.one / f13);
  double f12 = R(f0 * f0);
  double f10 = R(f13 * f13);
  f10 = R(f12 * f10);
  f12 = R(f12 * f13);
  double f9 = R(f10 * f0);
  const double f8 = R(f9 - f12);
  f9 = R(f9 * f13);
  f13 = R(f10 * k.three);
  f12 = R(f8 - f12);
  f10 = R(f9 * k.minusTwo);
  f0 = R(f12 + f0);
  f9 = R(f10 - f13);
  f13 = R(f13 - f10);
  double f11 = R(f9 + k.one);
  f11 = R(f11 * f7);
  f0 = R(std::fma(f0, f4, f11));
  f0 = R(std::fma(f13, f5, f0));
  return R(std::fma(f8, f6, f0));
}

// sub_8272EED0: a curve at a time. The search stops at the first key whose g
// is under zero or under the epsilon in size; with times that never decrease g
// never increases, so that is the first with g < epsilon and long curves are
// bisected for it (as in anim_curve.cpp).
constexpr i32 kBisectFrom = 8;

inline double Evaluate(const Constants &k, const Key *keys, const Curve &c,
                       bool half, double time) {
  const i32 count = c.count;
  if (!count)
    return c.fixed;
  keys += c.first;
  const double scale = k.curveScale;
  const auto distance = [&](i32 i) {
    const double at = double(float(double(i64(keys[i].time))));
    return double(float(-std::fma(at, scale, -time)));
  };
  i32 i = 0;
  double g = 0.0;
  if (count >= kBisectFrom && c.sorted && time == time) {
    i32 end = count;
    while (i < end) {
      const i32 mid = i + (end - i) / 2;
      if (distance(mid) < k.epsilon)
        end = mid;
      else
        i = mid + 1;
    }
    if (i < count)
      g = distance(i);
  } else {
    for (; i < count; ++i) {
      g = distance(i);
      if (g < k.zero || std::fabs(g) < k.epsilon)
        break;
    }
  }
  if (i == count) // past the last key
    return Value(keys[count - 1].value, half);
  if (g < k.zero && i)
    return Interpolate(k, keys[i - 1], keys[i], half, scale, time);
  return Value(keys[i].value, half);
}

// Products and dot products as the recompiled code has them: flushed, the
// four lanes summed as vaddvq_f32 does (lane i is element 3 - i).
#if REX_FPCR_ONE_MODE
inline float32x4_t Flush(float32x4_t v) { return v; } // the FPU does it
#else
inline float32x4_t Flush(float32x4_t v) { return sincos::FZ4(v); }
#endif

// q x (axis * sin, cos), or that alone for the first axis turned.
template <int Axis, bool First>
inline float32x4_t Turn(const sincos::Constants &sc, const Constants &k,
                        double angle, float32x4_t q) {
  float s, c;
  sincos::NativeSinCos(&sc, R(angle * k.half), s, c);
  const float o = float(k.identity0), l = float(k.identity1);
  const float32x4_t axis = {1.0f, Axis == 2 ? l : o, Axis == 1 ? l : o,
                            Axis == 0 ? l : o};
  const float32x4_t p = Flush(vmulq_f32(Flush(axis), Flush(float32x4_t{c, s, s, s})));
  if constexpr (First)
    return p;
  const auto sign = [](float32x4_t v, u32 l0, u32 l1, u32 l2, u32 l3) {
    const uint32x4_t m = {l0 << 31, l1 << 31, l2 << 31, l3 << 31};
    return vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(v), m));
  };
  q = Flush(q);
  // Elements (0, 1, 2, 3) are lanes (3, 2, 1, 0).
  const float32x4_t a = sign(p, 0, 0, 1, 0); // -e1
  const float32x4_t b = sign(p, 0, 1, 0, 0); // -e2
  const float32x4_t d = sign(p, 0, 0, 0, 1); // -e0
  const float32x4_t e = sign(p, 0, 1, 1, 1); // -e0 -e1 -e2
  const float32x4_t swapped = vrev64q_f32(q);          // (e1, e0, e3, e2)
  const float32x4_t halves = vextq_f32(q, q, 2);       // (e2, e3, e0, e1)
  const float32x4_t reversed = vextq_f32(swapped, swapped, 2);
  const float32x4_t m0 = Flush(vmulq_f32(a, reversed));
  const float32x4_t m1 = Flush(vmulq_f32(b, halves));
  const float32x4_t m2 = Flush(vmulq_f32(d, swapped));
  const float32x4_t m3 = Flush(vmulq_f32(e, q));
  // (l0 + l1) + (l2 + l3) of each: lanes 3..0 from m0..m3.
  const float32x4_t lo = Flush(vpaddq_f32(m3, m2)), hi = Flush(vpaddq_f32(m1, m0));
  return Flush(vpaddq_f32(lo, hi));
}

inline u32 Bits(double v) {
  const float f = float(v);
  u32 b;
  std::memcpy(&b, &f, 4);
  return b;
}

// What the native code takes: a clip of curves (type 3), no bone filter set
// (bdAnimKeyframeSample's globals: a slot that moves only part of the body), a
// skeleton within bounds.
constexpr u32 kFilterName = 0x82DC99E8, kFilterDepth = 0x82DC99F8;

inline bool Filtered(const u8 *base) {
  return base[kFilterName] != 0 || Ld32(base, kFilterDepth) != 0;
}

struct Plan {
  enum Part : u8 { kNone, kFixed, kCurves }; // no pointer, one key, curves
  struct Bone {
    u32 index, id;
    Part move = kNone, turn = kNone, size = kNone;
    u32 words[6];     // fixed translation and scale, the guest's bytes
    double angles[3]; // a fixed turn's
    u32 curves = 0;   // the first of its curves: move, turn, size
  };
  static constexpr u32 kTrackBytes = 36;
  static constexpr size_t kMaxKeys = 200000;

  u32 skeleton = 0, clip = 0;
  bool usable = false; // false: the game's code samples this pair
  bool tooLong = false;
  u32 bones = 0;
  double length = 0.0, rate = 0.0;
  std::vector<Bone> list; // the bones written, in the game's order
  std::vector<Curve> curves;
  std::vector<Key> keys;

  // What it was made from, to see that it is still there.
  u8 skeletonHead[20], rootHead[64], clipHead[16];
  std::vector<u8> trackBytes;
  u32 tracks = 0, trackCount = 0, checked = 0;

  size_t Bytes() const {
    return sizeof(*this) + list.capacity() * sizeof(Bone) +
           curves.capacity() * sizeof(Curve) + keys.capacity() * sizeof(Key) +
           trackBytes.capacity();
  }

  void AddCurve(const u8 *base, const Constants &k, u32 desc, bool half) {
    Curve c;
    const i32 count = i32(Ld32(base, desc));
    const u32 at = Ld32(base, desc + 4);
    if (!at) {
      c.fixed = k.zero;
    } else if (count <= 0) { // "past the last key" of none
      c.fixed = Value(Ld16(base, at - 6), half);
    } else if (keys.size() + size_t(count) > kMaxKeys) {
      tooLong = true; // nothing is read that the game would not get to
    } else {
      c.first = u32(keys.size());
      c.count = count;
      c.sorted = k.zero == 0.0 && k.epsilon > 0.0 && k.curveScale > 0.0;
      for (i32 i = 0; i < count; ++i) {
        const u32 va = at + u32(i) * 8;
        const u32 slope = Ld32(base, va + 4);
        Key key{i16(Ld16(base, va)), Ld16(base, va + 2), 0.0f};
        std::memcpy(&key.slope, &slope, 4);
        if (i && key.time < keys.back().time)
          c.sorted = false;
        keys.push_back(key);
      }
    }
    curves.push_back(c);
  }

  void AddBone(const u8 *base, const Constants &k, u32 track, u32 index,
               u32 id) {
    Bone b;
    b.index = index;
    b.id = id;
    b.curves = u32(curves.size());
    const auto part = [&](u32 slot) {
      return !Ld32(base, track + 4 * slot)               ? kNone
             : Ld16(base, track + 12 + 2 * slot) == 1 ? kFixed
                                                       : kCurves;
    };
    const auto fill = [&](Part p, u32 slot, u32 *words) {
      const u32 at = Ld32(base, track + 4 * slot);
      if (p == kFixed)
        std::memcpy(words, base + at + 4, 12);
      else if (p == kCurves)
        for (u32 c = 0; c < 3; ++c)
          AddCurve(base, k, at + 8 * c, true);
    };
    b.move = part(0);
    fill(b.move, 0, b.words);
    b.turn = part(1);
    if (b.turn != kNone) {
      const u32 at = Ld32(base, track + 4);
      for (u32 c = 0; c < 3; ++c) {
        if (b.turn == kFixed)
          b.angles[c] = R(R(double(i64(i16(Ld16(base, at + 2 + 2 * c))))) *
                          k.angleScale);
        else
          AddCurve(base, k, at + 8 * c, false);
      }
    }
    b.size = part(2);
    fill(b.size, 2, b.words + 3);
    list.push_back(b);
  }

  // A bone, its children, then its siblings: a track is looked for from the
  // one after the last that was found in its place.
  bool Walk(const u8 *base, const Constants &k, u32 node, u32 depth,
            u32 &next) {
    if (depth > 64)
      return false;
    for (; node; node = Ld32(base, node + 60)) {
      const u32 index = Ld32(base, node), id = Ld32(base, node + 4);
      if (index >= bones || list.size() >= kMaxBones)
        return false;
      u32 t = next;
      while (t < trackCount && Ld32(base, tracks + t * kTrackBytes + 18) != id)
        ++t;
      if (t < trackCount) {
        next += t == next;
        AddBone(base, k, tracks + t * kTrackBytes, index, id);
      } else {
        Bone b;
        b.index = index;
        b.id = id;
        list.push_back(b);
      }
      if (const u32 child = Ld32(base, node + 56))
        if (!Walk(base, k, child, depth + 1, next))
          return false;
    }
    return true;
  }

  void Make(const u8 *base, const Constants &k, u32 skeletonVa, u32 clipVa) {
    skeleton = skeletonVa;
    clip = clipVa;
    std::memcpy(skeletonHead, base + skeleton, sizeof(skeletonHead));
    std::memcpy(clipHead, base + clip, sizeof(clipHead));
    bones = Ld32(base, skeleton + 12);
    const u32 root = Ld32(base, skeleton + 16);
    if (Ld16(base, clip + 6) != 3 || !root || !bones || bones > kMaxBones)
      return;
    std::memcpy(rootHead, base + root, sizeof(rootHead));
    tracks = Ld32(base, clip);
    trackCount = Ld16(base, clip + 8);
    if (trackCount > 4 * kMaxBones)
      return;
    trackBytes.resize(size_t(trackCount) * kTrackBytes);
    if (trackCount)
      std::memcpy(trackBytes.data(), base + tracks, trackBytes.size());
    length = R(double(i64(Ld16(base, clip + 4))));
    rate = LdF(base, clip + 12);
    u32 next = 0;
    usable = Walk(base, k, root, 0, next) && !tooLong;
    // An index twice would keep parts of both.
    std::vector<bool> seen(bones);
    for (const Bone &b : list) {
      if (seen[b.index])
        usable = false;
      seen[b.index] = true;
    }
    if (!usable) {
      list = {};
      curves = {};
      keys = {};
    }
  }

  // Still what it was made from: the headers, the first and last track, and
  // each time another one of the rest.
  bool Current(const u8 *base) {
    if (std::memcmp(skeletonHead, base + skeleton, sizeof(skeletonHead)) != 0 ||
        std::memcmp(clipHead, base + clip, sizeof(clipHead)) != 0)
      return false;
    if (!usable)
      return true;
    if (std::memcmp(rootHead, base + Ld32(base, skeleton + 16),
                    sizeof(rootHead)) != 0)
      return false;
    const auto same = [&](u32 t) {
      return std::memcmp(trackBytes.data() + size_t(t) * kTrackBytes,
                         base + tracks + t * kTrackBytes, kTrackBytes) == 0;
    };
    if (!trackCount)
      return true;
    checked = checked + 1 < trackCount ? checked + 1 : 0;
    return same(0) && same(trackCount - 1) && same(checked);
  }

  // One bone's 48 bytes; the caller has them zero.
  void SampleBone(const Constants &k, const sincos::Constants &sc,
                  const Bone &b, double curveTime, u8 *out) const {
    const Key *const all = keys.data();
    const Curve *curve = curves.data() + b.curves;
    u32 flags = 0;
    Put32(out + 4, b.id);
    if (b.move != kNone) {
      flags |= 1;
      if (b.move == kFixed) {
        std::memcpy(out + 8, b.words, 12);
      } else {
        for (u32 c = 0; c < 3; ++c)
          PutF(out + 8 + 4 * c,
               float(Evaluate(k, all, *curve++, true, curveTime)));
        flags |= 128;
      }
    }
    if (b.turn != kNone) {
      double angle[3];
      if (b.turn == kFixed) {
        std::memcpy(angle, b.angles, sizeof(angle));
      } else {
        for (u32 c = 0; c < 3; ++c)
          angle[c] =
              R(Evaluate(k, all, *curve++, false, curveTime) * k.angleScale);
        flags |= 128;
      }
      // The z turn, then y, then x; an angle whose bits are zero is left out.
      const float32x4_t none = {1.0f, 0.0f, 0.0f, 0.0f};
      float32x4_t q =
          Bits(angle[2]) ? Turn<2, true>(sc, k, angle[2], none) : none;
      if (Bits(angle[1]))
        q = Turn<1, false>(sc, k, angle[1], q);
      if (Bits(angle[0]))
        q = Turn<0, false>(sc, k, angle[0], q);
      // Element 0 first, big-endian: the register's bytes from the top.
      const uint8x16_t r = vrev64q_u8(vreinterpretq_u8_f32(q));
      vst1q_u8(out + 20, vextq_u8(r, r, 8));
      flags |= 2;
    }
    if (b.size != kNone) {
      flags |= 4;
      if (b.size == kFixed) {
        std::memcpy(out + 36, b.words + 3, 12);
      } else {
        for (u32 c = 0; c < 3; ++c)
          PutF(out + 36 + 4 * c,
               float(Evaluate(k, all, *curve++, true, curveTime)));
        flags |= 128;
      }
    }
    Put32(out, flags);
  }

  // The pose at a time: 48 bytes for each of 'bones', any alignment.
  void Sample(const Constants &k, const sincos::Constants &sc, double time,
              u8 *out) const {
    if (time < k.minTime)
      time = k.minTime;
    if (time > length)
      time = length;
    std::memset(out, 0, size_t(bones) * kBoneBytes);
    const double curveTime = R(R(rate * time) * k.curveScale);
    for (const Bone &b : list)
      SampleBone(k, sc, b, curveTime, out + size_t(b.index) * kBoneBytes);
  }
};

} // namespace bd::engine::pose

#endif // __aarch64__
