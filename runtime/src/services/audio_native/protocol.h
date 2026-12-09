// SPDX-License-Identifier: GPL-3.0-or-later
// Formats the game reads or writes that the Ryujinx.Audio port keeps inside its server headers (audren/Server), copied here so that our
// own renderer (state.h, session.h) does not include those headers:
//   * the performance buffer's frame header, entry and detail layouts (versions 1 and 2): what the game reads back from RequestUpdate's
//     performance output (Ryujinx.Audio Renderer/Server/Performance/*.cs);
//   * the accessors of the three splitter destination parameter layouts (Renderer/Server/Splitter/ISplitterDestinationInParameter.cs);
//   * the upsampler's per-channel history (Renderer/Dsp/UpsamplerHelper.cs's UpsamplerBufferState).
// The layouts are the console's; the field names follow Ryujinx (MIT). The wire structs of the update itself stay in
// audren/audren_types.h, which both renderers include.
#pragma once
#include <array>
#include <cstdint>
#include <type_traits>
#include "../audren/Constants.h"
#include "../audren/audren_common.h"
#include "../audren/audren_types.h"

namespace nxrt::audio_native {
namespace ar = ::nxrt::audren;

// ---- performance buffer (Renderer/Server/Performance) ----
#pragma pack(push, 1)
struct PerfHeaderV1 {
    uint32_t Magic;
    int32_t EntryCount;
    int32_t EntryDetailCount;
    int32_t NextOffset;
    int32_t TotalProcessingTime;
    uint32_t VoiceDropCount;
    void SetDspRunningBehind(bool) {}
    void SetIndex(uint32_t) {}
    void SetStartRenderingTicks(uint64_t) {}
};
static_assert(sizeof(PerfHeaderV1) == 0x18);
struct PerfHeaderV2 {
    uint32_t Magic;
    int32_t EntryCount;
    int32_t EntryDetailCount;
    int32_t NextOffset;
    int32_t TotalProcessingTime;
    uint32_t VoiceDropCount;
    uint64_t StartRenderingTicks;
    uint32_t Index;
    bool IsDspRunningBehind;
    uint8_t Padding[11];
    void SetDspRunningBehind(bool b) { IsDspRunningBehind = b; }
    void SetIndex(uint32_t i) { Index = i; }
    void SetStartRenderingTicks(uint64_t t) { StartRenderingTicks = t; }
};
static_assert(sizeof(PerfHeaderV2) == 0x30);
struct PerfEntryV1 {
    int32_t NodeId;
    int32_t StartTime;
    int32_t ProcessingTime;
    ar::PerformanceEntryType EntryType;
    uint8_t Padding[3];
};
static_assert(sizeof(PerfEntryV1) == 0x10);
struct PerfEntryV2 {
    int32_t NodeId;
    int32_t StartTime;
    int32_t ProcessingTime;
    ar::PerformanceEntryType EntryType;
    uint8_t Padding[11];
};
static_assert(sizeof(PerfEntryV2) == 0x18);
struct PerfDetailV1 {
    int32_t NodeId;
    int32_t StartTime;
    int32_t ProcessingTime;
    ar::PerformanceDetailType DetailType;
    ar::PerformanceEntryType EntryType;
    uint8_t Padding[2];
};
static_assert(sizeof(PerfDetailV1) == 0x10);
struct PerfDetailV2 {
    int32_t NodeId;
    int32_t StartTime;
    int32_t ProcessingTime;
    ar::PerformanceDetailType DetailType;
    ar::PerformanceEntryType EntryType;
    uint8_t Padding[10];
};
static_assert(sizeof(PerfDetailV2) == 0x18);
#pragma pack(pop)
// Offsets the DSP writes through (the same in every layout): the header's entry count, an entry's start and processing times.
constexpr uint32_t kPerfEntryCountOffset = 4, kPerfStartTimeOffset = 4, kPerfProcessingTimeOffset = 8;
constexpr uint32_t kPerfMagic = 0x46524550;  // "PERF"
constexpr int32_t kPerfMaxFrameDetails = 100;

// ---- splitter destination parameters (ISplitterDestinationInParameter) ----
// Version 2a carries fixed-point Q14 filters; this is the conversion the console applies.
inline ar::BiquadFilterParameter2 to_float_biquad(const ar::BiquadFilterParameter1& f) {
    ar::BiquadFilterParameter2 r{};
    r.enable = f.enable;
    for (int k = 0; k < 3; k++) r.numerator[k] = static_cast<float>(f.numerator[k]) / 16384.0f;
    for (int k = 0; k < 2; k++) r.denominator[k] = static_cast<float>(f.denominator[k]) / 16384.0f;
    return r;
}
inline ar::BiquadFilterParameter2 to_float_biquad(const ar::BiquadFilterParameter2& f) { return f; }
template <class P>
struct DestinationParam {
    static int32_t id(const P& p) { return p.id; }
    static int32_t destination(const P& p) { return p.destination_id; }
    static const float* volumes(const P& p) { return p.mix_buffer_volume; }
    static bool used(const P& p) { return p.is_used; }
    static bool reset_prev_volume(const P& p) { return p.reset_prev_volume; }
    static std::array<ar::BiquadFilterParameter2, 2> filters(const P& p) {
        if constexpr (std::is_same_v<P, ar::SplitterDestinationInParameterVersion1>) return {};
        else return {to_float_biquad(p.biquad_filters[0]), to_float_biquad(p.biquad_filters[1])};
    }
};

// ---- aux and capture rings (Renderer/Dsp/State/AuxiliaryBufferHeader.cs) ----
// A ring's header in the game's memory: the CPU's info block (read/write offsets, lost and total sample counts, 0x40 bytes), then the
// DSP's; the samples follow.
constexpr uint64_t kAuxInfoSize = 0x40, kAuxHeaderSize = 0x80;

// ---- upsampler (UpsamplerHelper.UpsamplerBufferState) ----
struct UpsamplerChannelState {
    static constexpr int32_t HistoryLength = 20;
    float Scale = 0.0f;
    std::array<float, HistoryLength> History{};
    bool Initialized = false;
    int32_t Phase = 0;
};

}  // namespace nxrt::audio_native
