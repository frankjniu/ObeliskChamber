// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] pipeline_stats (measurement, default empty): what the driver's compiler made of chosen shaders.
//
// With the key set to shader hash prefixes (commas or spaces) or `all`, every whole graphics pipeline and every compute pipeline that uses
// a listed shader is created with VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR, and the driver's statistics for each of its executables
// (VK_KHR_pipeline_executable_properties: registers, instructions, spills, ... whatever the driver names) are logged once per shader
// combination, next to the register count the console's compiler gave the same shader (control section +0x4c, ShaderControl::console_regs).
// The log lines ("pipeline stats:") are read by tools/shaders/pipeline_stats_report.py.
//
// Why: registers per thread limit how many warps a shader keeps in flight. Comparing the PC count with the console's tells whether
// translation costs registers (Ryujinx's structuring, fp16 widened to fp32), and an edit (lighting_edit.py, a SPIR-V pass) can be judged
// by the registers it frees without a timing A/B. Off: the device and every pipeline are exactly as without the key.
#pragma once
#include <volk.h>

#include "nvn_shaders.h"

namespace nxrt::nvn::be::gpu {

// One stage of a pipeline: its Vulkan stage and the translated shader (null when the stage was generated, e.g. a pass-through).
struct StatsStage {
    VkShaderStageFlagBits bit = VK_SHADER_STAGE_VERTEX_BIT;
    const ShaderInfo* shader = nullptr;
};

// True when [nvn] pipeline_stats lists one of these shaders and the device has VK_KHR_pipeline_executable_properties enabled: the
// caller then adds VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR to the pipeline's flags and calls pipeline_stats_report once it exists.
bool pipeline_stats_wanted(const StatsStage* stages, int n);

// Logs the statistics of each executable of `pipe` (any thread). `kind` is "compute", "graphics" or a fragment variant ("graphics-no-output", ...). Each kind and
// shader combination is logged once; later pipelines with the same shaders (other render state) are only counted.
void pipeline_stats_report(VkPipeline pipe, const char* kind, const StatsStage* stages, int n);

}  // namespace nxrt::nvn::be::gpu
