// SPDX-License-Identifier: GPL-3.0-or-later
// The console DSP's estimated processing time of each of our records (cmd.h), for voice dropping (session.h): what the Ryujinx.Audio
// port's CommandProcessingTimeEstimatorVersion1 to 5 give for the same command, picked by the game's revision as the port's BehaviourInfo
// does (version 1; 2 from REV5; 3 from REV8; 4 from REV10; 5 from REV11). The generator (generator.h) stores each record's estimate and
// adds it to the frame's total, as the port's CommandBuffer.AddCommand does.
//
// The constants and the arithmetic (the same C++ types in the same order, so the float results and the conversions to uint are the
// port's) follow Ryujinx.Audio's CommandProcessingTimeEstimatorVersion1-5 (Ryujinx, MIT). The command fields the estimators read come
// from the record: a command's own `Enabled` is always true when the port estimates it (only a depop prepare starts disabled, and its
// estimate does not look), so the effect estimates take their "enabled" branch whatever the effect's state; the limiters read the
// effect's state (IsEffectEnabled), which the record carries. Checked against the port record by record in
// tests/test_audio_native_session.cpp.
#pragma once
#include <cstdint>
#include <limits>
#include <utility>

#include "cmd.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

class Estimator {
  public:
    // The estimator version for a revision (the port's BehaviourInfo.GetCommandProcessingTimeEstimatorVersion).
    template <class Behaviour>
    static int32_t version_for(const Behaviour& b) {
        auto at = [&](int n) { return Behaviour::CheckFeatureSupported(b.UserRevision, Behaviour::BaseRevisionMagic + Behaviour::Revision(n)); };
        if (at(11)) return 5;
        if (at(10)) return 4;
        if (at(8)) return 3;
        if (at(5)) return 2;
        return 1;
    }

    Estimator() = default;
    Estimator(int32_t version, uint32_t sample_count, uint32_t buffer_count) : version_(version), n_(sample_count), b_(buffer_count) {
        if (version < 1 || version > 5) NXAUDREN_FATAL("Unsupported processing time estimator version.");
    }

    uint32_t operator()(const Record& r) const {
        switch (version_) {
            case 1: return v1(r);
            case 2: return v2(r);
            default: return v3(r);  // 3, 4 and 5 (4 and 5 override some types)
        }
    }

  private:
    using T = CommandType;

    // C# `(uint)x` as the port converts it (estimator_detail::FloatToUInt32): truncation; NaN and negative give 0; 2^32 and up saturate.
    static uint32_t u(float v) {
        if (!(v > 0.0f)) return 0;
        if (v >= 4294967296.0f) return std::numeric_limits<uint32_t>::max();
        return static_cast<uint32_t>(v);
    }
    static uint32_t by_channels(uint16_t channels, float c1, float c2, float c4, float c6) {
        switch (channels) {
            case 1: return u(c1);
            case 2: return u(c2);
            case 4: return u(c4);
            case 6: return u(c6);
            default: NXAUDREN_FATAL("CommandProcessingTimeEstimator: NotImplementedException (unsupported channel count)");
        }
    }
    static int volume_count(const MixRampGroupedCmd& g) {
        int count = 0;
        for (uint32_t i = 0; i < g.count; i++)
            if (g.v0[i] != 0.0f || g.v1[i] != 0.0f) count++;
        return count;
    }
    // The data source estimates: the port's whole expression in one (the same types and the same shape, so a compiler that fuses a
    // multiply and an add does it the same way on both sides).
    static float source_cost(float baseCost, float costPerSample, const SourceCmd& s, uint32_t sampleCount) {
        const uint32_t SampleRate = s.p.rate;
        const float Pitch = s.p.pitch;
        return baseCost + (costPerSample * (((static_cast<float>(SampleRate) / 200.0f) / sampleCount) * (Pitch * 0.000030518f)));
    }
    static float source_cost_v2(float baseCost, float costPerSample, const SourceCmd& s, uint32_t sampleCount) {
        const uint32_t SampleRate = s.p.rate;
        const float Pitch = s.p.pitch;
        return baseCost + (costPerSample * (((static_cast<float>(SampleRate) / 200.0f) / sampleCount) * (Pitch * 0.000030518f) - 1.0f));
    }
    template <class C>
    static const C& as(const Record& r) {
        return std::get<C>(r.cmd);
    }

    uint32_t v1(const Record& r) const {
        const uint32_t _sampleCount = n_, _bufferCount = b_;
        switch (static_cast<T>(r.port_type)) {
            case T::Performance: return 1454;
            case T::ClearMixBuffer: return u(_sampleCount * 0.83f * _bufferCount * 1.2f);
            case T::BiquadFilter: return u(_sampleCount * 58.0f * 1.2f);
            case T::MixRampGrouped: return u(_sampleCount * 14.4f * 1.2f * volume_count(as<MixRampGroupedCmd>(r)));
            case T::MixRamp: return u(_sampleCount * 14.4f * 1.2f);
            case T::DepopPrepare: return 1080;
            case T::VolumeRamp: return u(_sampleCount * 9.8f * 1.2f);
            case T::PcmInt16DataSourceVersion1: return u(as<SourceCmd>(r).p.pitch * 0.25f * 1.2f);
            case T::AdpcmDataSourceVersion1: return u(as<SourceCmd>(r).p.pitch * 0.46f * 1.2f);
            case T::DepopForMixBuffers: {
                const uint32_t mixBufferCount = as<DepopForMixCmd>(r).count;
                return u(_sampleCount * 8.9f * mixBufferCount);
            }
            case T::CopyMixBuffer: return 0;  // as the console (and the port): 0 even though version 1 generates it
            case T::Mix: return u(_sampleCount * 10.0f * 1.2f);
            case T::Delay: return u(_sampleCount * as<EffectCmd>(r).delay.channel_count * 202.5f);
            case T::Reverb: return u(750u * _sampleCount * as<EffectCmd>(r).reverb.channel_count * 1.2f);
            case T::Reverb3d: return u(530u * _sampleCount * as<EffectCmd>(r).reverb3d.channel_count * 1.2f);
            case T::AuxiliaryBuffer: return 15956;
            case T::Volume: return u(_sampleCount * 8.8f * 1.2f);
            case T::CircularBufferSink: return 55;
            case T::DownMixSurroundToStereo: return 16108;
            case T::Upsample: return 357915;
            case T::DeviceSink: return 10042;
            default: return 0;  // PCM float and version 2 sources, limiters, multi-tap filters, capture, compressor, filtered mixes, fill
        }
    }

    uint32_t v2(const Record& r) const {
        const uint32_t _sampleCount = n_, _bufferCount = b_;
        const bool s160 = _sampleCount == 160;
        switch (static_cast<T>(r.port_type)) {
            case T::Performance: return s160 ? u(489.35f) : u(491.18f);
            case T::ClearMixBuffer: {
                float costPerBuffer = 668.8f, baseCost = 193.2f;
                if (s160) costPerBuffer = 260.4f, baseCost = 139.65f;
                return u(baseCost + costPerBuffer * _bufferCount);
            }
            case T::BiquadFilter: return s160 ? u(4813.2f) : u(6915.4f);
            case T::MixRampGrouped: {
                const float CostPerSample = 7.245f;
                return u(_sampleCount * CostPerSample * volume_count(as<MixRampGroupedCmd>(r)));
            }
            case T::MixRamp: return s160 ? u(1859.0f) : u(2286.1f);
            case T::DepopPrepare: return s160 ? u(306.62f) : u(293.22f);
            case T::VolumeRamp: return s160 ? u(1403.9f) : u(1884.3f);
            case T::PcmInt16DataSourceVersion1: {
                float costPerSample = 1195.5f, baseCost = 7797.0f;
                if (s160) costPerSample = 749.27f, baseCost = 6138.9f;
                return u(source_cost(baseCost, costPerSample, as<SourceCmd>(r), _sampleCount));
            }
            case T::AdpcmDataSourceVersion1: {
                float costPerSample = 3564.1f, baseCost = 6225.5f;
                if (s160) costPerSample = 2125.6f, baseCost = 9039.5f;
                return u(source_cost(baseCost, costPerSample, as<SourceCmd>(r), _sampleCount));
            }
            case T::DepopForMixBuffers: return s160 ? u(762.96f) : u(726.96f);
            case T::CopyMixBuffer: return s160 ? u(836.32f) : u(1000.9f);
            case T::Mix: return s160 ? u(1342.2f) : u(1833.2f);
            case T::Delay: {
                const uint16_t c = as<EffectCmd>(r).delay.channel_count;
                if (s160) return by_channels(c, 41636.0f, 97861.0f, 192520.0f, 301760.0f);
                return by_channels(c, 8770.3f, 25741.0f, 47551.0f, 81629.0f);
            }
            case T::Reverb: {
                const uint16_t c = as<EffectCmd>(r).reverb.channel_count;
                if (s160) return by_channels(c, 97192.0f, 103280.0f, 109580.0f, 115070.0f);
                return by_channels(c, 136460.0f, 145750.0f, 154800.0f, 161970.0f);
            }
            case T::Reverb3d: {
                const uint16_t c = as<EffectCmd>(r).reverb3d.channel_count;
                if (s160) return by_channels(c, 138840.0f, 135430.0f, 199180.0f, 247350.0f);
                return by_channels(c, 199950.0f, 195200.0f, 290580.0f, 363490.0f);
            }
            case T::AuxiliaryBuffer: return s160 ? u(7177.9f) : u(9499.8f);
            case T::Volume: return s160 ? u(1280.3f) : u(1737.8f);
            case T::CircularBufferSink: {
                float costPerBuffer = 1726.0f, baseCost = 1369.7f;
                if (s160) costPerBuffer = 853.63f, baseCost = 1284.5f;
                return u(baseCost + costPerBuffer * as<CircularSinkCmd>(r).count);
            }
            case T::DownMixSurroundToStereo: return s160 ? u(10009.0f) : u(14577.0f);
            case T::Upsample: return s160 ? u(292000.0f) : u(0.0f);
            case T::DeviceSink:
                if (as<DeviceSinkCmd>(r).count == 2) return s160 ? u(9261.5f) : u(9336.1f);
                return s160 ? u(9111.8f) : u(9566.7f);
            case T::PcmFloatDataSourceVersion1: {
                float costPerSample = 3490.9f, baseCost = 10091.0f;
                if (s160) costPerSample = 2310.4f, baseCost = 7845.3f;
                return u(source_cost(baseCost, costPerSample, as<SourceCmd>(r), _sampleCount));
            }
            default: return 0;  // version 2 sources, limiters, multi-tap filters, capture, compressor, filtered mixes, fill
        }
    }

    // Version 3, with version 4's and 5's overrides.
    uint32_t v3(const Record& r) const {
        const uint32_t SampleCount = n_, BufferCount = b_;
        const bool s160 = SampleCount == 160;
        const bool v4 = version_ >= 4, v5 = version_ >= 5;
        switch (static_cast<T>(r.port_type)) {
            case T::Performance: return s160 ? u(498.17f) : u(489.42f);
            case T::ClearMixBuffer: {
                float costPerBuffer = 440.68f, baseCost = 0;
                if (s160) costPerBuffer = 266.65f;
                return u(baseCost + costPerBuffer * BufferCount);
            }
            case T::BiquadFilter: return s160 ? u(4173.2f) : u(5585.1f);
            case T::MixRampGrouped: {
                float costPerSample = 6.4434f;
                if (s160) costPerSample = 6.708f;
                return u(SampleCount * costPerSample * volume_count(as<MixRampGroupedCmd>(r)));
            }
            case T::MixRamp: return s160 ? u(1968.7f) : u(2459.4f);
            case T::DepopPrepare: return 0;
            case T::VolumeRamp: return s160 ? u(1425.3f) : u(1700.0f);
            case T::PcmInt16DataSourceVersion1: {
                float costPerSample = 710.143f, baseCost = 7853.286f;
                if (s160) costPerSample = 427.52f, baseCost = 6329.442f;
                return u(source_cost(baseCost, costPerSample, as<SourceCmd>(r), SampleCount));
            }
            case T::AdpcmDataSourceVersion1: {
                float costPerSample = 3564.1f, baseCost = 9736.702f;
                if (s160) costPerSample = 2125.6f, baseCost = 7913.808f;
                return u(source_cost(baseCost, costPerSample, as<SourceCmd>(r), SampleCount));
            }
            case T::DepopForMixBuffers: return s160 ? u(739.64f) : u(910.97f);
            case T::CopyMixBuffer: return s160 ? u(842.59f) : u(986.72f);
            case T::Mix: return s160 ? u(1402.8f) : u(1853.2f);
            case T::Delay: {
                const uint16_t c = as<EffectCmd>(r).delay.channel_count;
                if (v5) {
                    if (s160) return by_channels(c, 8929.0f, 25501.0f, 47760.0f, 82203.0f);
                    return by_channels(c, 11941.0f, 37197.0f, 69750.0f, 12004.0f);
                }
                if (s160) return by_channels(c, 8929.04f, 25500.75f, 47759.62f, 82203.07f);
                return by_channels(c, 11941.05f, 37197.37f, 69749.84f, 120042.40f);
            }
            case T::Reverb: {
                const uint16_t c = as<EffectCmd>(r).reverb.channel_count;
                if (v5) {
                    if (s160) return by_channels(c, 81475.0f, 84975.0f, 91625.0f, 95332.0f);
                    return by_channels(c, 120170.0f, 125260.0f, 135750.0f, 141130.0f);
                }
                if (s160) return by_channels(c, 81475.05f, 84975.0f, 91625.15f, 95332.27f);
                return by_channels(c, 120174.47f, 25262.22f, 135751.23f, 141129.23f);
            }
            case T::Reverb3d: {
                const uint16_t c = as<EffectCmd>(r).reverb3d.channel_count;
                if (v5) {
                    if (s160) return by_channels(c, 116750.0f, 125910.0f, 146340.0f, 165810.0f);
                    return by_channels(c, 170290.0f, 183880.0f, 214700.0f, 243850.0f);
                }
                if (s160) return by_channels(c, 116754.0f, 125912.05f, 146336.03f, 165812.66f);
                return by_channels(c, 170292.34f, 183875.63f, 214696.19f, 243846.77f);
            }
            case T::AuxiliaryBuffer: return s160 ? u(7182.14f) : u(9435.96f);
            case T::Volume: return s160 ? u(1311.1f) : u(1713.6f);
            case T::CircularBufferSink: {
                float costPerBuffer = 770.26f, baseCost = 0.0f;
                if (s160) costPerBuffer = 531.07f;
                return u(baseCost + costPerBuffer * as<CircularSinkCmd>(r).count);
            }
            case T::DownMixSurroundToStereo: return s160 ? u(9949.7f) : u(14679.0f);
            case T::Upsample: return s160 ? u(312990.0f) : u(0.0f);
            case T::DeviceSink:
                if (as<DeviceSinkCmd>(r).count == 2) return s160 ? u(8980.0f) : u(9221.9f);
                return s160 ? u(9177.9f) : u(9725.9f);
            case T::PcmFloatDataSourceVersion1: {
                float costPerSample = 3490.9f, baseCost = 10090.9f;
                if (s160) costPerSample = 2310.4f, baseCost = 7845.25f;
                return u(source_cost(baseCost, costPerSample, as<SourceCmd>(r), SampleCount));
            }
            case T::PcmInt16DataSourceVersion2:
            case T::PcmFloatDataSourceVersion2:
            case T::AdpcmDataSourceVersion2: {
                const SourceCmd& s = as<SourceCmd>(r);
                const auto [baseCost, costPerSample] = cost_by_format(SampleCount, s.p.format, s.p.quality);
                return u(source_cost_v2(baseCost, costPerSample, s, SampleCount));
            }
            case T::LimiterVersion1: {
                const EffectCmd& e = as<EffectCmd>(r);
                return limiter_common(e.limiter.channel_count, e.enabled);
            }
            case T::LimiterVersion2: {
                const EffectCmd& e = as<EffectCmd>(r);
                if (!e.limiter.statistics_enabled || !e.enabled) return limiter_common(e.limiter.channel_count, e.enabled);
                if (s160) return by_channels(e.limiter.channel_count, 23309.0f, 29954.0f, 35807.0f, 58340.0f);
                return by_channels(e.limiter.channel_count, 33526.0f, 43549.0f, 52190.0f, 85527.0f);
            }
            case T::MultiTapBiquadFilter:
                if (!v4) return 0;
                return s160 ? u(7424.5f) : u(9730.4f);
            case T::CaptureBuffer:
                if (!v4) return 0;
                return s160 ? u(435.2f) : u(5858.26f);  // enabled (the command's own flag); the port's numbers
            case T::Compressor: {
                if (!v5) return 0;
                const EffectCmd& e = as<EffectCmd>(r);
                const uint16_t c = e.compressor.channel_count;
                if (s160) {
                    if (e.compressor.statistics_enabled) return by_channels(c, 22100.0f, 33211.0f, 41587.0f, 58819.0f);
                    return by_channels(c, 19052.0f, 29852.0f, 37904.0f, 55020.0f);
                }
                if (e.compressor.statistics_enabled) return by_channels(c, 32518.0f, 49102.0f, 61685.0f, 87250.0f);
                return by_channels(c, 27963.0f, 44016.0f, 56183.0f, 81862.0f);
            }
            case T::BiquadFilterAndMix:
                if (!v5) return 0;
                if (as<BiquadMixCmd>(r).ramp) return s160 ? 5204 : 6683;
                return s160 ? 3427 : 4752;
            case T::MultiTapBiquadFilterAndMix:
                if (!v5) return 0;
                if (as<BiquadMixCmd>(r).ramp) return s160 ? 7939 : 10669;
                return s160 ? 6256 : 8683;
            default: return 0;  // fill buffer
        }
    }

    // The port's GetCostByFormat for version 2 sources: {base cost, cost per sample}.
    static std::pair<float, float> cost_by_format(uint32_t sampleCount, SourceFormat format, SrcQuality quality) {
        const bool s160 = sampleCount == 160;
        auto bad_quality = [] { NXAUDREN_FATAL("DataSourceVersion2: NotImplementedException (sample rate conversion quality)"); };
        switch (static_cast<ar::SampleFormat>(static_cast<uint8_t>(format))) {
            case ar::SampleFormat::PcmInt16:
                switch (quality) {
                    case SrcQuality::Default: return s160 ? std::pair{6329.44f, 427.52f} : std::pair{7853.28f, 710.14f};
                    case SrcQuality::High: return s160 ? std::pair{8049.42f, 371.88f} : std::pair{10138.84f, 610.49f};
                    case SrcQuality::Low: return s160 ? std::pair{5062.66f, 423.43f} : std::pair{5810.96f, 676.72f};
                    default: bad_quality();
                }
                break;
            case ar::SampleFormat::PcmFloat:
                switch (quality) {
                    case SrcQuality::Default: return s160 ? std::pair{7845.25f, 2310.4f} : std::pair{10090.9f, 3490.9f};
                    case SrcQuality::High: return s160 ? std::pair{9446.36f, 2308.91f} : std::pair{12520.85f, 3480.61f};
                    case SrcQuality::Low: return s160 ? std::pair{9446.36f, 2308.91f} : std::pair{12520.85f, 3480.61f};
                    default: bad_quality();
                }
                break;
            case ar::SampleFormat::Adpcm:
                switch (quality) {
                    case SrcQuality::Default: return s160 ? std::pair{7913.81f, 1827.66f} : std::pair{9736.70f, 2756.37f};
                    case SrcQuality::High: return s160 ? std::pair{9607.81f, 1829.29f} : std::pair{12154.38f, 2731.31f};
                    case SrcQuality::Low: return s160 ? std::pair{6517.48f, 1824.61f} : std::pair{7929.44f, 2732.15f};
                    default: bad_quality();
                }
                break;
            default: break;
        }
        NXAUDREN_FATAL("DataSourceVersion2: NotImplementedException (sample format)");
    }

    uint32_t limiter_common(uint16_t channels, bool enabled) const {
        if (n_ == 160) {
            if (enabled) return by_channels(channels, 21392.0f, 26829.0f, 32405.0f, 52219.0f);
            return by_channels(channels, 897.0f, 931.55f, 975.39f, 1016.8f);
        }
        if (enabled) return by_channels(channels, 30556.0f, 39011.0f, 48270.0f, 76712.0f);
        return by_channels(channels, 874.43f, 921.55f, 945.26f, 992.26f);
    }

    int32_t version_ = 1;
    uint32_t n_ = 0, b_ = 0;
};

}  // namespace nxrt::audio_native
