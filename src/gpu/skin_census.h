/**
 * @file    gpu/skin_census.h
 * @brief   How often the same skinned mesh is drawn with the same bones in
 *          one frame (bd_skin_census): the most a "skin once per frame"
 *          change could save of the GPU's vertex work.
 *
 * @license BSD 3-Clause License
 *          See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

namespace bd::gpu {
struct GuestShader;
namespace skin_census {

bool Enabled();
// Draw Thread, from the SetStreamSource / SetIndices hooks.
void NoteStream(u32 stream, u32 buffer_guest, u32 offset, u32 stride);
void NoteIndices(u32 indices_guest);
// Draw Thread, each game draw.
void NoteDraw(u32 device_guest, const GuestShader *vs, u32 count,
              i32 base_vertex, u32 start_index, u32 start_vertex,
              bool indexed);
// Draw Thread, the end of each rendered frame.
void FrameEnd();

} // namespace skin_census
} // namespace bd::gpu
