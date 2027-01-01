/**
 * @file    platform/switch/denormal_census.cpp
 * @brief   The denormal census build's counts, written to the SD card.
 *
 * tools/switch/denormal_census.py puts a counter behind every scalar single the
 * game code loads, stores or rounds. The counters are plain (several threads
 * may lose a count to each other; whether a place met a denormal at all is what
 * matters). tools/switch/denormal_census.py --report names the places.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "platform/switch/denormal_census.h"

#if defined(REBLUE_DENORMAL_CENSUS)

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>

#include "core/app_root.h"
#include "core/logging.h"
#include "core/threading.h"
#include "reblue_pch.h"

extern "C" {
u32 g_reblue_dn_count[REBLUE_DN_SITES];
u32 g_reblue_dn_first[REBLUE_DN_SITES];
u32 g_reblue_dn_last[REBLUE_DN_SITES];
}

namespace bd::platform {
namespace {

void Write(const std::filesystem::path &path, unsigned seconds) {
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  std::FILE *file = std::fopen(tmp.string().c_str(), "wb");
  if (!file)
    return;
  std::fprintf(file, "# denormal census: sites=%u seconds=%u\n",
               unsigned(REBLUE_DN_SITES), seconds);
  unsigned places = 0;
  for (u32 i = 0; i < REBLUE_DN_SITES; ++i) {
    if (!g_reblue_dn_count[i])
      continue;
    ++places;
    std::fprintf(file, "%u %u %08x %08x\n", unsigned(i),
                 unsigned(g_reblue_dn_count[i]), unsigned(g_reblue_dn_first[i]),
                 unsigned(g_reblue_dn_last[i]));
  }
  const bool ok = !std::ferror(file);
  if (std::fclose(file) != 0 || !ok)
    return;
  std::error_code ec;
  std::filesystem::remove(path, ec);
  std::filesystem::rename(tmp, path, ec);
  BD_INFO("[denormals] {} places after {} s", places, seconds);
}

} // namespace

void DenormalCensusStart() {
  const std::filesystem::path path = bd::AppRootFolder() / "denormals.txt";
  BD_INFO("[denormals] census build: {} places counted, written every 15 s "
          "to {}",
          unsigned(REBLUE_DN_SITES), path.string());
  // Not thread::detach(): libnx has none, and it throws.
  bd::DetachThread(std::thread([path] {
    for (unsigned s = 15;; s += 15) {
      std::this_thread::sleep_for(std::chrono::seconds(15));
      Write(path, s);
    }
  }));
}

} // namespace bd::platform

#else

namespace bd::platform {
void DenormalCensusStart() {}
} // namespace bd::platform

#endif
