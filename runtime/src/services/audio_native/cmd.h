// SPDX-License-Identifier: GPL-3.0-or-later
// Our own command list: what one audio frame asks the DSP to do, as plain records. Step 2 of replacing the Ryujinx.Audio port: the
// bridge (bridge.h) runs these records, so whoever builds them (today a conversion of the port's command list, next our own command
// generator) is independent of the DSP. Field meanings follow the console's DSP commands; the order and contents of a frame's list
// must match what the port's CommandGenerator builds (Ryujinx, MIT), which the shadow mode checks.
//
// Voice, filter, depop and effect-result memory is still the port's layout (audren_types.h / VoiceState); the records point at it.
#pragma once
#include <cstdint>
#include <cstring>
#include <variant>
#include <vector>

#include "../audren/Dsp/Command/ICommand.h"
#include "../audren/audren_types.h"
#include "voice_source.h"

namespace nxrt::audren {
class UpsamplerInfo;
}

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

// Field-wise equality for the port's wire structs the records carry (filters, aux addresses).
inline bool operator==(const ar::BiquadFilterParameter2& a, const ar::BiquadFilterParameter2& b) {
    return a.enable == b.enable && std::memcmp(a.numerator, b.numerator, sizeof(a.numerator)) == 0 &&
           std::memcmp(a.denominator, b.denominator, sizeof(a.denominator)) == 0;
}
inline bool operator==(const ar::AuxiliaryBufferAddresses& a, const ar::AuxiliaryBufferAddresses& b) {
    return a.send_buffer_info == b.send_buffer_info && a.send_buffer_info_base == b.send_buffer_info_base &&
           a.return_buffer_info == b.return_buffer_info && a.return_buffer_info_base == b.return_buffer_info_base;
}

struct ClearCmd {
    bool operator==(const ClearCmd&) const = default;
};
struct SourceCmd {
    SourceParams p;
    uint16_t out = 0;
    uint32_t count = 0;  // wave buffers in wb
    WaveBufferDesc wb[kWaveBuffers];
    ar::VoiceState* state = nullptr;
    bool operator==(const SourceCmd&) const = default;
};
struct VolumeCmd {
    int32_t in = 0, out = 0;
    float v0 = 0, v1 = 0;
    bool ramp = false;  // false: v1 only
    bool operator==(const VolumeCmd&) const = default;
};
struct MixCmd {
    int32_t in = 0, out = 0;
    float volume = 0;
    bool operator==(const MixCmd&) const = default;
};
struct MixRampCmd {
    int32_t in = 0, out = 0;
    float v0 = 0, v1 = 0;
    ar::VoiceState* state = nullptr;
    int32_t last = 0;  // last_samples slot
    bool operator==(const MixRampCmd&) const = default;
};
struct MixRampGroupedCmd {
    uint32_t count = 0;
    uint16_t in[24] = {}, out[24] = {};
    float v0[24] = {}, v1[24] = {};
    ar::VoiceState* state = nullptr;
    bool operator==(const MixRampGroupedCmd&) const = default;
};
struct DepopPrepareCmd {
    uint32_t count = 0;
    uint16_t out[24] = {};
    ar::VoiceState* state = nullptr;
    float* depop = nullptr;
    bool operator==(const DepopPrepareCmd&) const = default;
};
struct DepopForMixCmd {
    uint32_t offset = 0, count = 0;
    float decay = 0;
    float* depop = nullptr;
    bool operator==(const DepopForMixCmd&) const = default;
};
struct DownMixCmd {
    uint16_t in[6] = {}, out[6] = {};
    float coefs[4] = {};
    bool operator==(const DownMixCmd&) const = default;
};
struct BiquadCmd {
    int32_t in = 0, out = 0;
    uint32_t stages = 0;  // 1: one filter (tdf2); 2+: a multi-tap chain (df1 stages)
    ar::BiquadFilterParameter2 filter[4] = {};
    bool init[4] = {};  // clear that stage's state first
    ar::BiquadFilterState* state = nullptr;  // `stages` consecutive states
    bool operator==(const BiquadCmd&) const = default;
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
    bool operator==(const BiquadMixCmd&) const = default;
};
struct CopyCmd {
    int32_t in = 0, out = 0;
    bool operator==(const CopyCmd&) const = default;
};
struct FillCmd {
    float* dst = nullptr;
    int32_t length = 0;
    float value = 0;
    bool operator==(const FillCmd&) const = default;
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
    bool operator==(const EffectCmd& o) const {
        if (kind != o.kind || key != o.key || enabled != o.enabled || long_pre_delay != o.long_pre_delay || channels != o.channels ||
            result != o.result || std::memcmp(in, o.in, sizeof(in)) != 0 || std::memcmp(out, o.out, sizeof(out)) != 0)
            return false;
        switch (kind) {
            case FxKind::Delay: return std::memcmp(&delay, &o.delay, sizeof(delay)) == 0;
            case FxKind::Reverb: return std::memcmp(&reverb, &o.reverb, sizeof(reverb)) == 0;
            case FxKind::Reverb3d: return std::memcmp(&reverb3d, &o.reverb3d, sizeof(reverb3d)) == 0;
            case FxKind::LimiterV1:
            case FxKind::LimiterV2: return std::memcmp(&limiter, &o.limiter, sizeof(limiter)) == 0;
            case FxKind::Compressor: return std::memcmp(&compressor, &o.compressor, sizeof(compressor)) == 0;
        }
        return false;
    }
};
struct AuxCmd {
    int32_t in = 0, out = 0;
    ar::AuxiliaryBufferAddresses info{};
    uint64_t ret_ring = 0, send_ring = 0;  // game rings: read (return) and written (send)
    uint32_t size = 0, update = 0, offset = 0;
    bool enabled = false;
    bool operator==(const AuxCmd&) const = default;
};
struct CaptureCmd {
    int32_t in = 0;
    uint64_t cpu_info = 0, dsp_info = 0, ring = 0;
    uint32_t size = 0, update = 0, offset = 0;
    bool enabled = false;
    bool operator==(const CaptureCmd&) const = default;
};
struct CircularSinkCmd {
    uint32_t count = 0;
    uint16_t in[6] = {};
    uint64_t buffer = 0, size = 0, offset = 0;
    bool operator==(const CircularSinkCmd&) const = default;
};
// Step 5 (upsample.h): the upsampler, the device sink and performance markers.
struct UpsampleCmd {
    ar::UpsamplerInfo* info = nullptr;  // the session's upsampler: input buffer indices, per-channel state, output buffer
    uint32_t buffer_count = 0;          // the frame's mix buffer count (caps the channels upsampled)
    uint32_t in_samples = 0;            // the frame's sample count at the renderer's rate
    uint32_t count = 0;                 // inputs, and their buffer indices (copied for the list comparison)
    uint16_t in[6] = {};
    bool operator==(const UpsampleCmd&) const = default;
};
struct DeviceSinkCmd {
    const float* buffers = nullptr;  // the mix buffers, or the upsampler's output
    uint64_t buffers_len = 0;        // floats
    uint32_t count = 0;              // inputs
    uint16_t in[6] = {};
    bool operator==(const DeviceSinkCmd&) const = default;
};
struct PerfCmd {
    int32_t* base = nullptr;  // the performance entry in the game's buffer
    uint32_t start = 0, entries = 0, time = 0;  // byte offsets of its start time, entry count and processing time
    uint8_t kind = 0;  // 1: start, 2: end
    bool operator==(const PerfCmd&) const = default;
};
// Any other command of the port's (none is generated today): run as the port's own object.
struct PortCmd {
    ar::ICommand* cmd = nullptr;
    bool operator==(const PortCmd&) const { return true; }  // different objects on each side: compared by type and node only
};

using Cmd = std::variant<ClearCmd, SourceCmd, VolumeCmd, MixCmd, MixRampCmd, MixRampGroupedCmd, DepopPrepareCmd, DepopForMixCmd, DownMixCmd,
                         BiquadCmd, BiquadMixCmd, CopyCmd, FillCmd, EffectCmd, AuxCmd, CaptureCmd, CircularSinkCmd, UpsampleCmd,
                         DeviceSinkCmd, PerfCmd, PortCmd>;

struct Record {
    int32_t node = 0;
    bool enabled = true;  // false: skipped (the port's depop prepare for a voice that was not playing, and dropped voices)
    uint8_t port_type = 0;  // the port's CommandType, for logs and per-type counts
    Cmd cmd;
};

}  // namespace nxrt::audio_native
