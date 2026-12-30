/**
 * @file    engine/fast_forward.cpp
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "engine/fast_forward.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>

#include "core/memory_helpers.h"
#include "engine/frame_clock.h"

REXCVAR_DEFINE_BOOL(bd_fast_forward, false, "Cheats",
                    "bd_fast_forward_button speeds the game up (cheats menu: "
                    "L3 + R3).");
REXCVAR_DEFINE_INT32(bd_fast_forward_button, 0, "Cheats",
                     "Fast-forward button: 0 = L3, 1 = R3, 2 = Minus (which "
                     "the camp menu also uses).")
    .range(0, 2);
REXCVAR_DEFINE_BOOL(bd_fast_forward_toggle, true, "Cheats",
                    "Fast-forward: false = while the button is held, true = "
                    "the button turns it on and off.");
REXCVAR_DEFINE_INT32(bd_fast_forward_rate, 2, "Cheats",
                     "Fast-forward speed: 2, 3, 4, 6 or 8 times. The CPU sets "
                     "the limit in crowded places.")
    .range(2, 8);

REX_EXTERN(__imp__RtlEnterCriticalSection);
REX_EXTERN(__imp__RtlLeaveCriticalSection);
REX_EXTERN(bdSceneUpdate);
REX_EXTERN(bdSceneUpdateAlt);
REX_EXTERN(bdSoundCueUpdate);

namespace bd::engine::fast_forward {

namespace addr {
// The critical section bdMainGameStep holds around its update section.
inline constexpr u32 kUpdateLock = 0x827A7F14;
inline constexpr u32 kPadZeroBlock = 0x82DDA768;
} // namespace addr

namespace {

using Clock = std::chrono::steady_clock;

// Past this much extra update time in one frame the rest is left out, so the
// picture still moves when the CPU cannot reach the rate.
constexpr double kExtraBudgetSeconds = 0.080;

// Fields of the pad block that are true for one tick only.
constexpr u32 kPadEdgeOffsets[] = {0x10, 0x14, 0x18};

// Scene task: child list and flag word, as bdMainGameStep tests them.
constexpr u32 kTaskParent = 64;
constexpr u32 kTaskFlags = 88;
constexpr u32 kTaskFlagAlt = 0x1;
constexpr u32 kTaskFlagRun = 0x10;
constexpr u32 kTaskDead = 0xDEAD0000;

std::atomic<bool> g_active{false};
std::atomic<float> g_speed{1.0f};
bool g_on = false;
bool g_armed = false;
u32 g_mainObject = 0;

Clock::time_point g_windowStart{};
int g_windowTicks = 0;

double Since(Clock::time_point t) {
  return std::chrono::duration<double>(Clock::now() - t).count();
}

void CountTicks(int ticks) {
  g_windowTicks += ticks;
  const double seconds = Since(g_windowStart);
  if (seconds < 0.5)
    return;
  g_speed.store(static_cast<float>(g_windowTicks / seconds / 30.0),
                std::memory_order_relaxed);
  g_windowStart = Clock::now();
  g_windowTicks = 0;
}

// One root of bdMainGameStep's update section (0x82126B78 to 0x82126C10).
void UpdateRoot(PPCContext &ctx, u8 *base, u32 root) {
  if (!root)
    return;
  const u32 flags = mem::load<u32>(root + kTaskFlags);
  if (mem::load<u32>(root + kTaskParent) && !(flags & kTaskFlagRun))
    return;
  if ((flags & kTaskDead) == kTaskDead)
    return;
  ctx.r3.u64 = root;
  if (flags & kTaskFlagAlt)
    bdSceneUpdateAlt(ctx, base);
  else
    bdSceneUpdate(ctx, base);
}

} // namespace

bool Enabled() { return REXCVAR_GET(bd_fast_forward); }
Button TheButton() {
  return static_cast<Button>(
      std::clamp(REXCVAR_GET(bd_fast_forward_button), 0, kButtonCount - 1));
}
bool ToggleMode() { return REXCVAR_GET(bd_fast_forward_toggle); }

i32 Rate() {
  const i32 rate = REXCVAR_GET(bd_fast_forward_rate);
  // A value between two steps, from the config file, takes the lower one.
  i32 best = kRates[0];
  for (const i32 r : kRates)
    if (r <= rate)
      best = r;
  return best;
}

void SetEnabled(bool on) {
  rex::cvar::SetFlagByName("bd_fast_forward", on ? "true" : "false");
}
void SetButton(Button button) {
  rex::cvar::SetFlagByName("bd_fast_forward_button",
                           std::to_string(static_cast<i32>(button)));
}
void SetToggleMode(bool toggle) {
  rex::cvar::SetFlagByName("bd_fast_forward_toggle", toggle ? "true" : "false");
}
void SetRate(i32 rate) {
  rex::cvar::SetFlagByName("bd_fast_forward_rate", std::to_string(rate));
}

void Sample(bool held, bool allowed) {
  if (!Enabled() || !allowed) {
    g_on = false;
    g_armed = false;
  } else if (!held) {
    if (!ToggleMode())
      g_on = false;
    g_armed = true;
  } else if (g_armed) {
    g_on = ToggleMode() ? !g_on : true;
    g_armed = false;
  }
  const bool active = g_on;
  if (active && !g_active.load(std::memory_order_relaxed)) {
    g_windowStart = Clock::now();
    g_windowTicks = 0;
    g_speed.store(static_cast<float>(Rate()), std::memory_order_relaxed);
  }
  g_active.store(active, std::memory_order_relaxed);
}

bool Active() { return g_active.load(std::memory_order_relaxed); }
float MeasuredSpeed() { return g_speed.load(std::memory_order_relaxed); }

void StepBegin(u32 mainObject) { g_mainObject = mainObject; }

void RunExtraUpdates(PPCContext &ctx, u8 *base) {
  const u32 object = g_mainObject;
  g_mainObject = 0;
  // With interpolation still on (the frame it starts in) the step may not have
  // been a tick at all.
  if (!object || !Active() || !TickDue() || InterpolationActive())
    return;

  // A press belongs to the tick that already ran.
  for (const u32 offset : kPadEdgeOffsets)
    mem::try_store<u32>(addr::kPadZeroBlock + offset, 0);

  const Clock::time_point start = Clock::now();
  const int extra = Rate() - 1;
  int done = 0;
  for (; done < extra && Since(start) < kExtraBudgetSeconds; ++done) {
    CountExtraTick();
    ctx.r3.u64 = addr::kUpdateLock;
    __imp__RtlEnterCriticalSection(ctx, base);
    UpdateRoot(ctx, base, mem::load<u32>(object));
    UpdateRoot(ctx, base, mem::load<u32>(object + 4));
    ctx.r3.u64 = 0;
    bdSoundCueUpdate(ctx, base);
    ctx.r3.u64 = addr::kUpdateLock;
    __imp__RtlLeaveCriticalSection(ctx, base);
  }
  CountTicks(done + 1);
}

} // namespace bd::engine::fast_forward
