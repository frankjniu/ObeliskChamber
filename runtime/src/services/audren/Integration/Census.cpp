// SPDX-License-Identifier: GPL-3.0-or-later
// Implementation of the [audio] census (see Census.h).
#include "Census.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

#include "../Dsp/Command/CommandList.h"
#include "../Dsp/Command/DataSourceVersion2Command.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audren::census {

namespace {

constexpr size_t kTypeCount = static_cast<size_t>(CommandType::FillBuffer) + 1;

const char* const kTypeNames[kTypeCount] = {
    "Invalid", "PcmInt16DataSourceV1", "PcmInt16DataSourceV2", "PcmFloatDataSourceV1", "PcmFloatDataSourceV2", "AdpcmDataSourceV1",
    "AdpcmDataSourceV2", "Volume", "VolumeRamp", "BiquadFilter", "BiquadFilterFloatCoeff", "Mix", "MixRamp", "MixRampGrouped",
    "DepopPrepare", "DepopForMixBuffers", "Delay", "Upsample", "DownMixSurroundToStereo", "AuxiliaryBuffer", "DeviceSink",
    "CircularBufferSink", "Reverb", "Reverb3d", "Performance", "ClearMixBuffer", "CopyMixBuffer", "LimiterV1", "LimiterV2",
    "MultiTapBiquadFilter", "MultiTapBiquadFilterFloatCoeff", "CaptureBuffer", "Compressor", "BiquadFilterAndMix",
    "BiquadFilterAndMixFloatCoeff", "MultiTapBiquadFilterAndMix", "MultiTapBiquadFilterAndMixFloatCoef", "AuxiliaryBufferGrouped",
    "FillMixBuffer", "BiquadFilterCrossFade", "MultiTapBiquadFilterCrossFade", "FillBuffer",
};

// Data-source detail: sample format (0..6) x resampler quality (0..2) x whether the voice needs resampling (rate or pitch differ).
constexpr size_t kFormats = 7, kQualities = 3;
const char* const kFormatNames[kFormats] = {"invalid", "pcm8", "pcm16", "pcm24", "pcm32", "float", "adpcm"};
const char* const kQualityNames[kQualities] = {"default", "high", "low"};

struct Window {
    uint64_t frames = 0;
    std::array<uint64_t, kTypeCount> commands{};
    std::array<uint32_t, kTypeCount> peak{};  // most commands of one type in one frame
    uint64_t sources[kFormats][kQualities][2] = {};
    uint32_t peakSources = 0;  // most data-source commands (voice channels) in one frame
};

int64_t gSeconds = -1;  // [audio] census, read once
Window gWin;            // DSP thread only

bool IsDataSourceV2(CommandType t) {
    return t == CommandType::PcmInt16DataSourceVersion2 || t == CommandType::PcmFloatDataSourceVersion2 ||
           t == CommandType::AdpcmDataSourceVersion2;
}

void Flush(uint32_t sampleRate, uint32_t sampleCount) {
    const double seconds = sampleRate ? static_cast<double>(gWin.frames) * sampleCount / sampleRate : 0.0;
    std::string line;
    char part[160];
    for (size_t i = 0; i < kTypeCount; i++) {
        if (!gWin.commands[i]) continue;
        std::snprintf(part, sizeof(part), " %s %.1f/frame (peak %u)", kTypeNames[i], static_cast<double>(gWin.commands[i]) / gWin.frames,
                      gWin.peak[i]);
        line += part;
    }
    NXLOG_I("audren", "census: %llu frames (%.1f s), commands:%s", static_cast<unsigned long long>(gWin.frames), seconds,
            line.empty() ? " none" : line.c_str());
    line.clear();
    for (size_t f = 0; f < kFormats; f++)
        for (size_t q = 0; q < kQualities; q++)
            for (size_t r = 0; r < 2; r++) {
                if (!gWin.sources[f][q][r]) continue;
                std::snprintf(part, sizeof(part), " %s/%s/%s %.1f/frame", kFormatNames[f], kQualityNames[q], r ? "resampled" : "native-rate",
                              static_cast<double>(gWin.sources[f][q][r]) / gWin.frames);
                line += part;
            }
    NXLOG_I("audren", "census: voice channels (format/src quality/rate):%s, peak %u in one frame", line.empty() ? " none" : line.c_str(),
            gWin.peakSources);
    gWin = Window{};
}

}  // namespace

bool Enabled() {
    if (gSeconds < 0) gSeconds = config_get_int("audio", "census", 0);
    return gSeconds > 0;
}

void OnFrame(const CommandList& list) {
    std::array<uint32_t, kTypeCount> frame{};
    uint32_t sources = 0;
    for (const auto& command : list.Commands) {
        if (!command->Enabled) continue;
        const CommandType type = command->GetCommandType();
        const size_t t = static_cast<size_t>(type);
        if (t >= kTypeCount) continue;
        frame[t]++;
        if (IsDataSourceV2(type)) {
            const auto& ds = static_cast<const DataSourceVersion2Command&>(*command);
            const size_t f = static_cast<size_t>(ds.SampleFormat_), q = static_cast<size_t>(ds.SrcQuality);
            const bool resampled = ds.SampleRate != list.SampleRate || ds.Pitch != 1.0f;
            if (f < kFormats && q < kQualities) gWin.sources[f][q][resampled ? 1 : 0]++;
        }
        if (type == CommandType::PcmInt16DataSourceVersion1 || type == CommandType::PcmFloatDataSourceVersion1 ||
            type == CommandType::AdpcmDataSourceVersion1 || IsDataSourceV2(type))
            sources++;
    }
    for (size_t i = 0; i < kTypeCount; i++) {
        gWin.commands[i] += frame[i];
        if (frame[i] > gWin.peak[i]) gWin.peak[i] = frame[i];
    }
    if (sources > gWin.peakSources) gWin.peakSources = sources;
    gWin.frames++;
    if (list.SampleCount && list.SampleRate &&
        gWin.frames * list.SampleCount >= static_cast<uint64_t>(gSeconds) * list.SampleRate)
        Flush(list.SampleRate, list.SampleCount);
}

}  // namespace nxrt::audren::census
