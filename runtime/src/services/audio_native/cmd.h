// SPDX-License-Identifier: GPL-3.0-or-later
// Our own command list: what one audio frame asks the DSP to do, as plain records. Step 2 of replacing the Ryujinx.Audio port: the
// bridge (bridge.h) runs these records, so whoever builds them (today a conversion of the port's command list, next our own command
// generator) is independent of the DSP. Field meanings follow the console's DSP commands; the order and contents of a frame's list
// must match what the port's CommandGenerator builds (Ryujinx, MIT), which the shadow mode checks.
//
// Voice, filter, depop and effect-result memory is still the port's layout (audren_types.h / VoiceState); the records point at it.
#pragma once
#include <cstdint>
#include <variant>
#include <vector>

#include "../audren/Dsp/Command/ICommand.h"
#include "../audren/audren_types.h"
#include "voice_source.h"

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

struct ClearCmd {};
struct SourceCmd {
    SourceParams p;
    uint16_t out = 0;
    uint32_t count = 0;  // wave buffers in wb
    WaveBufferDesc wb[kWaveBuffers];
    ar::VoiceState* state = nullptr;
};
struct VolumeCmd {
    int32_t in = 0, out = 0;
    float v0 = 0, v1 = 0;
    bool ramp = false;  // false: v1 only
};
struct MixCmd {
    int32_t in = 0, out = 0;
    float volume = 0;
};
struct MixRampCmd {
    int32_t in = 0, out = 0;
    float v0 = 0, v1 = 0;
    ar::VoiceState* state = nullptr;
    int32_t last = 0;  // last_samples slot
};
struct MixRampGroupedCmd {
    uint32_t count = 0;
    uint16_t in[24] = {}, out[24] = {};
    float v0[24] = {}, v1[24] = {};
    ar::VoiceState* state = nullptr;
};
struct DepopPrepareCmd {
    uint32_t count = 0;
    uint16_t out[24] = {};
    ar::VoiceState* state = nullptr;
    float* depop = nullptr;
};
struct DepopForMixCmd {
    uint32_t offset = 0, count = 0;
    float decay = 0;
    float* depop = nullptr;
};
struct DownMixCmd {
    uint16_t in[6] = {}, out[6] = {};
    float coefs[4] = {};
};
struct BiquadCmd {
    int32_t in = 0, out = 0;
    uint32_t stages = 0;  // 1: one filter (tdf2); 2+: a multi-tap chain (df1 stages)
    ar::BiquadFilterParameter2 filter[4] = {};
    bool init[4] = {};  // clear that stage's state first
    ar::BiquadFilterState* state = nullptr;  // `stages` consecutive states
};
struct BiquadMixCmd {
    int32_t in = 0, out = 0;
    uint32_t taps = 1;  // 1 or 2
    ar::BiquadFilterParameter2 filter[2] = {};
    ar::BiquadFilterState* state[2] = {};
    ar::BiquadFilterState* prev[2] = {};
    bool init[2] = {};
    bool first = false;  // first mix buffer of this destination
    bool ramp = false;
    float v0 = 0, v1 = 0;
    ar::VoiceState* voice = nullptr;
    int32_t last = 0;
};
struct CopyCmd {
    int32_t in = 0, out = 0;
};
struct FillCmd {
    float* dst = nullptr;
    int32_t length = 0;
    float value = 0;
};
enum class FxKind : uint8_t { Delay, Reverb, Reverb3d, LimiterV1, LimiterV2, Compressor };
struct EffectCmd {
    FxKind kind = FxKind::Delay;
    const void* key = nullptr;  // identity of the effect's state across frames
    bool enabled = false;
    bool long_pre_delay = false;  // reverb
    uint16_t channels = 0;
    uint16_t in[6] = {}, out[6] = {};
    ar::EffectResultState* result = nullptr;  // limiter v2 / compressor statistics, or null
    union {
        ar::DelayParameter delay;
        ar::ReverbParameter reverb;
        ar::Reverb3dParameter reverb3d;
        ar::LimiterParameter limiter;
        ar::CompressorParameter compressor;
    };
    EffectCmd() : delay{} {}
};
struct AuxCmd {
    int32_t in = 0, out = 0;
    ar::AuxiliaryBufferAddresses info{};
    uint64_t ret_ring = 0, send_ring = 0;  // game rings: read (return) and written (send)
    uint32_t size = 0, update = 0, offset = 0;
    bool enabled = false;
};
struct CaptureCmd {
    int32_t in = 0;
    uint64_t cpu_info = 0, dsp_info = 0, ring = 0;
    uint32_t size = 0, update = 0, offset = 0;
    bool enabled = false;
};
struct CircularSinkCmd {
    uint32_t count = 0;
    uint16_t in[6] = {};
    uint64_t buffer = 0, size = 0, offset = 0;
};
// Not DSP work: performance markers, the device sink and the upsampler still run as the port's own command.
struct PortCmd {
    ar::ICommand* cmd = nullptr;
};

using Cmd = std::variant<ClearCmd, SourceCmd, VolumeCmd, MixCmd, MixRampCmd, MixRampGroupedCmd, DepopPrepareCmd, DepopForMixCmd, DownMixCmd,
                         BiquadCmd, BiquadMixCmd, CopyCmd, FillCmd, EffectCmd, AuxCmd, CaptureCmd, CircularSinkCmd, PortCmd>;

struct Record {
    int32_t node = 0;
    uint8_t port_type = 0;  // the port's CommandType, for logs and per-type counts
    Cmd cmd;
};

}  // namespace nxrt::audio_native
