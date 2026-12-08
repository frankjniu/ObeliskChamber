// SPDX-License-Identifier: GPL-3.0-or-later
// Constant-buffer census of chosen shaders ([nvn] cbuf_census, src/gfx/nvn/nvn_cbuf_census.cpp): for each listed shader, each
// constant bank it reads (uniform blocks c[3+n], push constants c[24+n], constant data c[1], compute c[0]) and each 32-bit word of it
// that the shader reads, whether the word ever changed over a window of frames, how many distinct values it took and whether it changes
// between draws of one frame or only between frames, and whether a GPU write may have changed it unseen. Measurement for constant-buffer
// specialisation (tools/shaders/cbuf_bake.py bakes the words that never change into the shader as constants). Render thread only. Off (an
// empty list) costs one check per draw and per recorded GPU write.
#pragma once
#include <cstdint>

#include "nvn_shaders.h"

namespace nxrt::nvn::be::gpu {

// The list is not empty (read once: [nvn] cbuf_census, cbuf_census_frames; the first call logs the "on" line).
bool cbuf_census_on();
// `s` is listed (its hash starts with a listed prefix) and its window is still open. Answered from a per-shader cache.
bool cbuf_census_listed(const ShaderInfo* s);
// One draw's or dispatch's contents of constant bank binding `b` of shader `s`: `bytes` readable bytes at `data` (null: not bound or not
// readable; the draw then counts as unbound for that bank, and its words as not constant). `gpu_addr`: the GPU address a uniform block
// is bound at (0 for other banks), matched against the GPU writes below. Call once per draw for each uniform-buffer binding of a listed shader.
void cbuf_census_record(const ShaderInfo& s, const DescriptorBinding& b, const uint8_t* data, uint64_t bytes, uint64_t gpu_addr = 0);
// The replay recorded a GPU write of [addr, addr + size) (gpu_wrote; `update`: a vkCmdUpdateBuffer, kWriteUpdate). Kept while the census is
// on; a uniform-block word bound inside such a range is marked updated and not counted constant. Off: one check.
void cbuf_census_gpu_write(uint64_t addr, uint64_t size, bool update);
// A frame was presented (replay_frame_presented): rewrites the TSV of each open window every 600 frames, and ends the windows that have
// seen cbuf_census_frames frames, writing their final TSV.
void cbuf_census_frame();
// Writes the final TSV of every shader whose window is still open (replay_shutdown).
void cbuf_census_flush();

}  // namespace nxrt::nvn::be::gpu
