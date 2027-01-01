/**
 * @file    engine/anim_sample.cpp
 * @brief   The clip sampler of the animations, native and on two cores.
 *
 * Posing the people of a full street is close to half of the Main Thread
 * (2026-12-30), and most of that is sub_82289888: a clip's curves for every
 * bone of the skeleton. anim_pose.h does it natively from a copy of the clip
 * (a Plan, made when the pair of skeleton and clip is first met).
 *
 * The second core: the time each animation slot will be sampled at is known
 * before the game gets there, from the slot as it is (cursor + rate * game
 * speed, wrapped or held at the clip's end). When a step's first
 * bdAnimationUpdate starts, the slots of the step before are gone through, and
 * the poses they will want are given to a helper thread. The Main Thread, at
 * sub_82289888, takes the pose if the helper made exactly that one (same clip
 * copy, same bits of time), or makes it itself: a pose nobody started, one that
 * was guessed wrong, a new character's. What it gets is the same either way.
 *
 * The helper reads plans only, never guest memory. Plans are thrown away when
 * the game takes resources out (ResourcesRemoved) and made anew when a pair
 * no longer has the clip and tracks it was made from.
 *
 * The first poses, and one in 256 after that, are also made by the game's code
 * and compared: one other byte and this stays off for the session (the log says
 * so).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "engine/anim_sample.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>

#include "core/logging.h"
#include "core/memory_helpers.h"
#include "core/threading.h"
#include "engine/anim_pose.h"
#include "platform/switch_tuning.h"

REXCVAR_DECLARE(bool, bd_frame_profile);
REXCVAR_DEFINE_BOOL(bd_native_anim_sample, true, "Switch",
                    "Sample the characters' animation clips with native code "
                    "from a copy of the clip. The same poses; checked against "
                    "the game's own code while playing. Read at start.");
REXCVAR_DEFINE_BOOL(bd_anim_two_cores, true, "Switch",
                    "Let a second core sample the animation clips ahead of the "
                    "Main Thread (needs bd_native_anim_sample). The same poses. "
                    "Read at start.");

namespace bd::engine::pose {

#if defined(__aarch64__)
namespace {

constexpr u32 kVerifyPoses = 3000;
constexpr u32 kVerifyEvery = 256;
constexpr size_t kMaxJobs = 512;
constexpr size_t kMaxPlanBytes = 24u << 20;
constexpr auto kLongestWait = std::chrono::microseconds(150);

// A visual object's animation slots, 56 bytes each from its first one's name.
constexpr u32 kSlotName = 1904, kSlotBytes = 56, kSlotCount = 2208;
constexpr u32 kSkeleton = 2620, kObjectBytes = 2624;
constexpr i32 kLoops = -28, kCursor = -8, kRate = -4, kAnim = 16; // in a slot
constexpr u32 kAnimClip = 12;
constexpr u32 kSpeed = 0x82DDA880; // the game's speed

enum State : u8 { kWaiting, kRunning, kDone, kTaken };

struct Job {
  std::atomic<u8> state{kTaken};
  const Plan *plan = nullptr;
  double time = 0.0;
  size_t at = 0; // its pose in g_poses
};

// Who wanted a pose in a step: an object's slot (its nth time in the step).
struct Use {
  u32 object, slot, anim, nth;
  const Plan *plan;
};

std::atomic<bool> g_owned{false};
thread_local bool t_owner = false; // the thread that runs the main steps
bool g_off = false;
Constants g_k;
const sincos::Constants *g_sc = nullptr;
std::unordered_map<u64, std::unique_ptr<Plan>> g_plans;
size_t g_planBytes = 0;
std::atomic<bool> g_removed{false};
std::vector<Use> g_uses, g_last;
u32 g_object = 0;
bool g_posted = false; // this step's jobs are out

Job g_jobs[kMaxJobs];
size_t g_jobCount = 0, g_nextJob = 0;
std::vector<u8> g_poses;

// Never destroyed: the helper waits on them until the process is gone.
std::mutex &g_mutex = *new std::mutex; // g_open, g_turn, g_active's start
std::condition_variable &g_wake = *new std::condition_variable;
bool g_open = false; // the jobs are there to be done
u64 g_turn = 0;
std::atomic<bool> g_active{false}; // the helper is in the jobs
bool g_started = false;
std::atomic<u64> g_helperNs{0};

u32 g_poseCount = 0; // compared poses count from here
struct {
  u32 buffer = 0, size = 0;
  const Plan *plan = nullptr;
  bool helper = false;
} g_check;
std::vector<u8> g_expected;

struct Stats {
  u64 steps = 0, poses = 0, helped = 0, waited = 0, late = 0, notReached = 0,
      notGuessed = 0, filtered = 0, others = 0, stale = 0, resets = 0,
      ownNs = 0, waitNs = 0;
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_stats;

i64 Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool SameBits(double a, double b) {
  return std::memcmp(&a, &b, sizeof(a)) == 0;
}

// The game's code runs with its own floating-point settings; the helper uses
// what the Main Thread has when it samples.
u64 ReadFpcr() {
  u64 v;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(v));
  return v;
}
void WriteFpcr(u64 v) { __asm__ __volatile__("msr fpcr, %0" : : "r"(v)); }
u64 g_fpcr = 0;

void HelperLoop() {
  bd::platform::SpreadCurrentThread(2);
  bd::platform::SetCurrentThreadPriority(0x3B); // as the Main Thread
  u64 seen = 0;
  for (;;) {
    size_t count;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      g_wake.wait(lock, [&] { return g_open && g_turn != seen; });
      seen = g_turn;
      count = g_jobCount;
      g_active.store(true, std::memory_order_relaxed);
    }
    WriteFpcr(g_fpcr);
    const i64 start = Now();
    // The first is the one the Main Thread is about to want: left for last.
    for (size_t n = 1; n <= count; ++n) {
      Job &job = g_jobs[n % count];
      u8 state = kWaiting;
      if (!job.state.compare_exchange_strong(state, kRunning,
                                             std::memory_order_acquire))
        continue;
      job.plan->Sample(g_k, *g_sc, job.time, g_poses.data() + job.at);
      job.state.store(kDone, std::memory_order_release);
    }
    g_helperNs.fetch_add(u64(Now() - start), std::memory_order_relaxed);
    g_active.store(false, std::memory_order_release);
  }
}

// The helper out of the jobs, and nothing left for it. After this plans and
// jobs may change.
void Stop() {
  if (!g_jobCount)
    return;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_open = false;
  }
  for (size_t i = 0; i < g_jobCount; ++i)
    g_jobs[i].state.store(kTaken, std::memory_order_relaxed);
  while (g_active.load(std::memory_order_acquire))
    std::this_thread::yield();
  g_jobCount = g_nextJob = 0;
}

void Reset() {
  Stop();
  g_plans.clear();
  g_planBytes = 0;
  g_uses.clear();
  g_last.clear();
  ++g_stats.resets;
}

float LdFloat(const u8 *base, u32 va) { return float(LdF(base, va)); }

// The poses of the step before, at the times they will be wanted now.
void Post(const u8 *base) {
  g_posted = true;
  static const bool two = REXCVAR_GET(bd_anim_two_cores);
  if (g_removed.exchange(false) || g_planBytes > kMaxPlanBytes)
    Reset();
  Stop();
  if (!two || g_last.empty() || !g_sc)
    return;
  const double speed = LdF(base, kSpeed);
  size_t bytes = 0, count = 0;
  for (const Use &use : g_last) {
    if (count == kMaxJobs)
      break;
    // The object may be gone; then its memory only has to be readable.
    if (!bd::mem::try_at<u8>(use.object) ||
        !bd::mem::try_at<u8>(use.object + kObjectBytes - 1))
      continue;
    const u32 slot = use.object + kSlotName + use.slot * kSlotBytes;
    if (Ld32(base, slot + kAnim) != use.anim ||
        Ld32(base, use.object + kSkeleton) != use.plan->skeleton)
      continue;
    const double rate = LdF(base, slot + kRate), length = use.plan->length;
    double cursor = LdF(base, slot + kCursor);
    for (u32 n = 0; n <= use.nth; ++n) {
      cursor = R(std::fma(rate, speed, cursor));
      if (cursor > length)
        cursor = Ld32(base, slot + kLoops) ? R(cursor - length) : length;
    }
    Job &job = g_jobs[count++];
    job.plan = use.plan;
    job.time = cursor;
    job.at = bytes;
    bytes += (size_t(use.plan->bones) * kBoneBytes + 63) & ~size_t(63);
  }
  if (!count)
    return;
  if (g_poses.size() < bytes)
    g_poses.resize(bytes + bytes / 4);
  for (size_t i = 0; i < count; ++i)
    g_jobs[i].state.store(kWaiting, std::memory_order_relaxed);
  if (!g_started) {
    g_started = true;
    bd::DetachThread(std::thread(HelperLoop));
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_jobCount = count;
    g_open = true;
    ++g_turn;
  }
  g_wake.notify_one();
}

// The helper's pose for this, or null: made here then.
const u8 *FromHelper(const Plan *plan, double time) {
  for (size_t n = 0; n < g_jobCount; ++n) {
    const size_t i = (g_nextJob + n) % g_jobCount;
    Job &job = g_jobs[i];
    if (job.plan != plan || !SameBits(job.time, time))
      continue;
    g_nextJob = i + 1 < g_jobCount ? i + 1 : 0;
    u8 state = kWaiting;
    if (job.state.compare_exchange_strong(state, kTaken,
                                          std::memory_order_acquire) ||
        state == kTaken) {
      ++g_stats.notReached;
      return nullptr;
    }
    if (state == kRunning) {
      ++g_stats.waited;
      const auto start = std::chrono::steady_clock::now();
      for (;;) {
        for (int k = 0; k < 32; ++k)
          __asm__ __volatile__("yield");
        state = job.state.load(std::memory_order_acquire);
        const auto waited = std::chrono::steady_clock::now() - start;
        if (state == kDone || waited > kLongestWait) {
          g_stats.waitNs += u64(
              std::chrono::duration_cast<std::chrono::nanoseconds>(waited)
                  .count());
          break;
        }
      }
      if (state != kDone) { // the helper is not on a core
        ++g_stats.late;
        return nullptr;
      }
    }
    ++g_stats.helped;
    return g_poses.data() + job.at;
  }
  g_stats.notGuessed += g_jobCount != 0;
  return nullptr;
}

// Which slot of the object this pose is for, so the next step's is known.
void Remember(const u8 *base, const Plan *plan, double time) {
  if (!g_object || g_uses.size() >= kMaxJobs)
    return;
  const u32 slots = Ld32(base, g_object + kSlotCount);
  for (u32 s = 0; s < slots && s < 5; ++s) {
    const u32 slot = g_object + kSlotName + s * kSlotBytes;
    const u32 anim = Ld32(base, slot + kAnim);
    if (!anim || Ld32(base, anim + kAnimClip) != plan->clip ||
        LdFloat(base, slot + kCursor) != float(time))
      continue;
    u32 nth = 0;
    for (const Use &use : g_uses)
      nth += use.object == g_object && use.slot == s;
    if (nth < 4)
      g_uses.push_back({g_object, s, anim, nth, plan});
    return;
  }
}

void Report() {
  static const bool on = REXCVAR_GET(bd_frame_profile);
  const auto now = std::chrono::steady_clock::now();
  if (!on || now - g_stats.since < std::chrono::seconds(10))
    return;
  const Stats &s = g_stats;
  const double steps = double(s.steps ? s.steps : 1);
  const u64 helper = g_helperNs.exchange(0, std::memory_order_relaxed);
  if (s.poses || s.filtered || s.others)
    BD_INFO("[anim-sample] {:.0f} s, a step: {:.1f} poses, {:.1f} from the "
            "second core ({:.2f} ms there), {:.2f} ms on the Main Thread + "
            "{:.3f} waiting; not reached {}, late {}, not guessed {}; the "
            "game's code: {} part-body, {} other clips; {} plans {:.1f} MB, "
            "{} made again, {} resets",
            std::chrono::duration<double>(now - s.since).count(),
            double(s.poses) / steps, double(s.helped) / steps,
            double(helper) / steps / 1e6, double(s.ownNs) / steps / 1e6,
            double(s.waitNs) / steps / 1e6, s.notReached, s.late, s.notGuessed,
            s.filtered, s.others, g_plans.size(),
            double(g_planBytes) / 1048576.0, s.stale, s.resets);
  g_stats = Stats{};
}

} // namespace

void StepBegin() {
  static const bool on = REXCVAR_GET(bd_native_anim_sample);
  if (!on || g_off)
    return;
  if (!t_owner) {
    if (g_owned.exchange(true)) {
      if (!g_off)
        BD_ERROR("[anim-sample] two threads run the main steps: off");
      g_off = true;
      return;
    }
    t_owner = true;
  }
  g_last.swap(g_uses);
  g_uses.clear();
  g_posted = false;
  ++g_stats.steps;
  Report();
}

u32 ObjectBegin(u8 *base, u32 object) {
  if (!t_owner || g_off)
    return 0;
  if (!g_posted)
    Post(base);
  const u32 before = g_object;
  g_object = object;
  return before;
}

void ObjectEnd(u32 before) {
  if (t_owner)
    g_object = before;
}

void ResourcesRemoved() { g_removed.store(true); }

bool Sample(PPCContext &ctx, u8 *base) {
  if (!t_owner || g_off)
    return false;
  if (!g_sc) {
    g_sc = sincos::Checked();
    if (!g_sc)
      return false;
    g_k.Load(base);
    ctx.fpscr.disableFlushMode();
    g_fpcr = ReadFpcr(); // the helper starts after this
  }
  if (Filtered(base)) {
    ++g_stats.filtered;
    return false;
  }
  if (g_removed.exchange(false))
    Reset();
  const u32 buffer = ctx.r3.u32, skeleton = ctx.r4.u32, clip = ctx.r5.u32;
  const double time = ctx.f1.f64;
  ctx.fpscr.disableFlushMode();

  std::unique_ptr<Plan> &held = g_plans[u64(skeleton) << 32 | clip];
  if (held && !held->Current(base)) {
    ++g_stats.stale;
    Stop();
    const Plan *const old = held.get();
    const auto of = [&](const Use &use) { return use.plan == old; };
    std::erase_if(g_uses, of);
    std::erase_if(g_last, of);
    g_planBytes -= held->Bytes();
    held.reset();
  }
  if (!held) {
    held = std::make_unique<Plan>();
    held->Make(base, g_k, skeleton, clip);
    g_planBytes += held->Bytes();
  }
  const Plan *const plan = held.get();
  if (!plan->usable) {
    ++g_stats.others;
    return false;
  }
  Remember(base, plan, time);
  ++g_stats.poses;
  const u32 size = plan->bones * kBoneBytes;
  const u8 *const made = FromHelper(plan, time);

  const u32 n = g_poseCount++;
  if (n < kVerifyPoses || n % kVerifyEvery == 0) [[unlikely]] {
    // Into a buffer of our own; Sampled() compares when the game's is there.
    g_expected.resize(size);
    if (made)
      std::memcpy(g_expected.data(), made, size);
    else
      plan->Sample(g_k, *g_sc, time, g_expected.data());
    g_check = {buffer, size, plan, made != nullptr};
    return false;
  }
  if (made) {
    std::memcpy(base + buffer, made, size);
    return true;
  }
  const i64 start = Now();
  plan->Sample(g_k, *g_sc, time, base + buffer);
  g_stats.ownNs += u64(Now() - start);
  return true;
}

void Sampled(u8 *base) {
  if (!t_owner || !g_check.size)
    return;
  const auto check = g_check;
  g_check = {};
  if (std::memcmp(base + check.buffer, g_expected.data(), check.size) != 0) {
    u32 at = 0;
    while (base[check.buffer + at] == g_expected[at])
      ++at;
    at &= ~3u;
    g_off = true;
    BD_ERROR("[anim-sample] a pose differs from the game's (skeleton {:08X}, "
             "clip {:08X}, bone {} word {}: {:08X}, the game's is {:08X}; {}): "
             "off for this session",
             check.plan->skeleton, check.plan->clip, at / kBoneBytes,
             at % kBoneBytes / 4, Ld32(g_expected.data(), at),
             Ld32(base, check.buffer + at),
             check.helper ? "second core" : "Main Thread");
    Reset();
    return;
  }
  if (g_poseCount == kVerifyPoses)
    BD_INFO("[anim-sample] {} poses identical to the game's: on", kVerifyPoses);
}

#else // the recompiled code's flushes are done another way there

void StepBegin() {}
u32 ObjectBegin(u8 *, u32) { return 0; }
void ObjectEnd(u32) {}
void ResourcesRemoved() {}
bool Sample(PPCContext &, u8 *) { return false; }
void Sampled(u8 *) {}

#endif

} // namespace bd::engine::pose
