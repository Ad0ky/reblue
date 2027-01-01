/**
 * @file    platform/switch/denormal_census.h
 * @brief   The denormal census build's counts (tools/switch/denormal_census.py).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

namespace bd::platform {

// Writes <install>/denormals.txt every 15 s. Does nothing in any other build.
void DenormalCensusStart();

} // namespace bd::platform
