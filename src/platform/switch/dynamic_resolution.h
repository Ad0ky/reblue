#pragma once
// Dynamic render resolution controller, ported from the Lost Odyssey Switch
// port (LostOdysseyRecomp/gpu/dynamic_resolution.h, same author): the render
// height follows the GPU's busy time per frame. Above the frame budget it
// steps down a rung (36 rows), and with room to spare it steps back up, never
// above the configured height nor below the minimum. Each change rebuilds the
// render targets, so changes are spaced out: down after about a second over
// budget, up after about three seconds of headroom.
#include <algorithm>
#include <cstdint>

namespace bd::platform::dynamic_resolution {

inline constexpr uint32_t Rung = 36;
inline constexpr uint32_t Lowest = 288;

// The lowest height it steps down to: whole steps below the base that stay at
// or above the minimum.
inline constexpr uint32_t Floor(uint32_t base, uint32_t minimum,
                                uint32_t step = Rung) {
  const uint32_t floor_height =
      std::clamp(minimum, Lowest, std::max(base, Lowest));
  return base > floor_height ? base - (base - floor_height) / step * step
                             : base;
}

struct Controller {
  // The share of the frame budget the GPU may use before stepping down, and
  // the share the next rung up must stay under (its cost scaled by its pixel
  // count) before stepping up.
  static constexpr double DownAt = 0.92, UpBelow = 0.80;
  static constexpr uint64_t WindowNs = 500'000'000ull,
                            DownHoldNs = 1'000'000'000ull,
                            UpHoldNs = 3'000'000'000ull;

  uint32_t base = 0, minimum = 0, height = 0, step = Rung;
  uint64_t windowStart = 0, windowBusy = 0, lastChange = 0;
  uint32_t windowFrames = 0, downStrikes = 0, upStrikes = 0,
           requestedMinimum = 0;
  double lastBusyMs = 0;

  // Once per frame. busyTotalNs: the GPU's running busy total. Returns the
  // height to render at, and whether it changed this frame.
  uint32_t Update(uint64_t nowNs, uint64_t busyTotalNs, uint32_t baseHeight,
                  uint32_t minimumHeight, double budgetMs, bool &changed,
                  uint32_t stepRows = Rung) {
    changed = false;
    stepRows = std::clamp(stepRows / 9 * 9, 9u, 180u);
    if (baseHeight != base || stepRows != step ||
        minimumHeight != requestedMinimum) {
      // Reconfigured: start over at the full height.
      base = baseHeight;
      step = stepRows;
      requestedMinimum = minimumHeight;
      minimum = Floor(base, minimumHeight, step);
      changed = height && height != base;
      height = base;
      Restart(nowNs, busyTotalNs);
      lastChange = nowNs;
      return height;
    }
    ++windowFrames;
    if (nowNs - windowStart < WindowNs)
      return height;
    const uint64_t busy = busyTotalNs - windowBusy;
    const uint32_t frames = windowFrames;
    Restart(nowNs, busyTotalNs);
    if (!busy || !frames)
      return height; // no timestamps (yet): keep the height
    const double busyMs = double(busy) / 1e6 / frames;
    lastBusyMs = busyMs;
    if (busyMs > budgetMs * DownAt) {
      upStrikes = 0;
      if (++downStrikes >= 2 && height > minimum &&
          nowNs - lastChange >= DownHoldNs) {
        // Two rungs when far over budget.
        const uint32_t steps = busyMs > budgetMs * 1.25 ? 2u : 1u;
        height = height - std::min(steps * step, height - minimum);
        Changed(nowNs, changed);
      }
      return height;
    }
    downStrikes = 0;
    if (height < base) {
      const double up = double(height + step) / height;
      if (busyMs * up * up < budgetMs * UpBelow) {
        if (++upStrikes >= 6 && nowNs - lastChange >= UpHoldNs) {
          height += step;
          Changed(nowNs, changed);
        }
      } else {
        upStrikes = 0;
      }
    }
    return height;
  }

private:
  void Restart(uint64_t nowNs, uint64_t busyTotalNs) {
    windowStart = nowNs;
    windowBusy = busyTotalNs;
    windowFrames = 0;
  }
  void Changed(uint64_t nowNs, bool &changed) {
    changed = true;
    lastChange = nowNs;
    downStrikes = upStrikes = 0;
  }
};

} // namespace bd::platform::dynamic_resolution
