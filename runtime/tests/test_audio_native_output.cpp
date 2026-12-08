// SPDX-License-Identifier: GPL-3.0-or-later
// Our output stage (src/services/audio_native/upsample.h) against the Ryujinx.Audio port's: the upsampler from 8, 16 and 32 kHz
// frames to 48 kHz (UpsamplerHelper), sample for sample over many frames so the carried history and phase are covered, and the device
// sink (DeviceSinkCommand) on stereo and 5.1 devices fed 2 or 6 inputs, including loud, out-of-range and NaN samples.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "../src/services/audio_native/upsample.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "../src/services/audren/Dsp/Command/DeviceSinkCommand.h"
#include "../src/services/audren/Dsp/UpsamplerHelper.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_output)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

bool same_bits(const float* a, const float* b, size_t n) { return std::memcmp(a, b, n * sizeof(float)) == 0; }

class Device : public ar::IHardwareDevice {
  public:
    explicit Device(uint32_t channels) : channels_(channels) {}
    std::vector<int16_t> out;
    std::vector<uint32_t> counts;
    void SetVolume(float) override {}
    float GetVolume() override { return 1.0f; }
    uint32_t GetSampleRate() override { return 48000; }
    uint32_t GetChannelCount() override { return channels_; }
    void AppendBuffer(ar::Span<const int16_t> data, uint32_t channels) override {
        out.insert(out.end(), data.begin(), data.end());
        counts.push_back(channels);
    }

  private:
    uint32_t channels_;
};

}  // namespace

NXTEST(upsampler_matches_the_port_from_8_16_and_32_khz) {
    for (int in_count : {40, 80, 160}) {
        std::mt19937 r(static_cast<uint32_t>(in_count));
        std::uniform_real_distribution<float> d(-30000.0f, 30000.0f);
        ar::UpsamplerBufferState port{};
        an::UpsamplerChannelState ours{};
        std::vector<float> in(static_cast<size_t>(in_count)), a(240), b(240);
        for (int frame = 0; frame < 400; frame++) {
            for (float& v : in) v = d(r);
            if (frame == 7) in[3] = 0.0f, in[4] = -0.0f;  // signed zeros pass through phase 0 as is
            ar::UpsamplerHelper::Upsample(ar::Span<float>(a.data(), a.size()), ar::Span<const float>(in.data(), in.size()), 240, in_count, port);
            an::upsample(b.data(), in.data(), 240, in_count, ours);
            if (!same_bits(a.data(), b.data(), 240)) {
                CHECK_MSG(false, "upsampled frame differs: " + std::to_string(in_count) + " in, frame " + std::to_string(frame));
                break;
            }
            CHECK_EQ(port.Phase, ours.Phase);
            CHECK(std::memcmp(port.History.data(), ours.History.data(), sizeof(float) * port.History.size()) == 0);
        }
        CHECK(port.Scale == ours.Scale);
        CHECK(ours.Initialized);
    }
}

NXTEST(upsampler_banks_match_the_port_bit_for_bit) {
    // Through the filter on unit impulses: each output is one tap of the bank, so any coefficient difference shows.
    for (int in_count : {40, 80, 160}) {
        for (int pos = 0; pos < 20; pos++) {
            ar::UpsamplerBufferState port{};
        an::UpsamplerChannelState ours{};
            std::vector<float> in(static_cast<size_t>(in_count) * 2, 0.0f), a(480), b(480);
            in[static_cast<size_t>(pos)] = 1.0f;
            for (int half = 0; half < 2; half++) {
                const float* src = in.data() + half * in_count;
                ar::UpsamplerHelper::Upsample(ar::Span<float>(a.data() + half * 240, 240), ar::Span<const float>(src, static_cast<size_t>(in_count)), 240,
                                              in_count, port);
                an::upsample(b.data() + half * 240, src, 240, in_count, ours);
            }
            CHECK_MSG(same_bits(a.data(), b.data(), 480), "impulse response differs: " + std::to_string(in_count) + " in, impulse at " + std::to_string(pos));
        }
    }
}

NXTEST(device_sink_matches_the_port_on_stereo_and_5_1_devices) {
    constexpr uint32_t kSamples = 240, kBuffers = 8;
    std::vector<float> mix(kBuffers * kSamples);
    std::mt19937 r(11);
    std::uniform_real_distribution<float> d(-40000.0f, 40000.0f);
    for (float& v : mix) v = d(r);
    mix[3] = std::numeric_limits<float>::quiet_NaN();
    mix[kSamples + 5] = std::numeric_limits<float>::infinity();
    mix[2 * kSamples + 9] = -std::numeric_limits<float>::infinity();
    mix[4 * kSamples + 1] = 32767.9f, mix[4 * kSamples + 2] = -32768.9f, mix[4 * kSamples + 3] = -0.7f;

    for (uint32_t channels : {2u, 6u}) {
        for (uint32_t inputs : {2u, 6u}) {
            // Inputs in an order that is not the buffers' order, as the game's sink names them.
            const uint16_t order[6] = {4, 1, 7, 0, 2, 5};
            Device port_dev(channels), our_dev(channels);
            ar::DeviceSinkCommand cmd;
            cmd.InputCount = inputs;
            cmd.InputBufferIndices.assign(order, order + inputs);
            cmd.Buffers = ar::Span<float>(mix.data(), mix.size());
            std::vector<float> scratch_mix(kBuffers * kSamples);
            ar::CommandList list(ar::Span<float>(scratch_mix.data(), scratch_mix.size()), kSamples, 48000, kBuffers, 0);
            list.OutputDevice = &port_dev;
            cmd.Process(list);

            const float* in[6] = {};
            for (uint32_t i = 0; i < inputs; i++) in[i] = mix.data() + static_cast<size_t>(order[i]) * kSamples;
            std::vector<int16_t> scratch;
            an::device_sink(our_dev, in, inputs, kSamples, scratch);

            const std::string what = std::to_string(channels) + " channels, " + std::to_string(inputs) + " inputs";
            CHECK_MSG(port_dev.out == our_dev.out, "device samples differ: " + what);
            CHECK_MSG(port_dev.counts == our_dev.counts, "channel count handed to the device differs: " + what);
        }
    }
}

NXTEST(device_sink_sends_a_mono_sink_at_its_own_count) {
    // The port writes past its buffer here (stride 2, one input); ours interleaves the one input at count 1.
    Device dev(2);
    std::vector<float> one(240, 1000.0f);
    const float* in[6] = {one.data()};
    std::vector<int16_t> scratch;
    an::device_sink(dev, in, 1, 240, scratch);
    REQUIRE(dev.counts.size() == 1u);
    CHECK_EQ(dev.counts[0], 1u);
    CHECK_EQ(dev.out.size(), 240u);
    CHECK_EQ(dev.out[239], 1000);
}
