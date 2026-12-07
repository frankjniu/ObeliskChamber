// SPDX-License-Identifier: GPL-3.0-or-later
// Step 5 of replacing the Ryujinx.Audio port: our own upsampler, device output and performance markers (the last three commands the
// native path ran through the port's own command objects).
//
//   upsample      a renderer at 32 kHz (or 16/8 kHz) is brought to the device's 48 kHz before the device sink: a 20-tap windowed-sinc
//                 polyphase filter (Blackman window, a = 0.18), one filter bank per output phase, per channel history kept in the
//                 port's UpsamplerBufferState (the session owns it).
//   device_sink   the final mix buffers to the device as interleaved 16-bit samples, saturated.
//   performance   start and end times of a node in the game's performance buffer, in microseconds since the frame began.
//
// The filter and the output layout follow Ryujinx.Audio's UpsamplerHelper, UpsampleCommand, DeviceSinkCommand and PerformanceCommand
// (Ryujinx, MIT). Our code; bit-exact with the port (tests/test_audio_native_output.cpp). One difference, on input the port can't
// handle: a sink with fewer inputs than a stereo device's two channels (a mono sink) writes past the port's buffer; ours sends the
// device the inputs it has, interleaved at that count.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "../audren/Dsp/UpsamplerHelper.h"  // UpsamplerBufferState: the per-channel state the session keeps
#include "../audren/Integration/IHardwareDevice.h"
#include "../audren/audren_common.h"

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

namespace upsampler {

constexpr int kTaps = 20, kCenter = 9;  // tap 9 is the input sample itself (phase 0)
using Bank = std::array<float, kTaps>;

// Tap i of the bank for an output `offset` (in input samples) past the newest-but-center input: sinc times the Blackman window.
inline Bank make_bank(float offset) {
    constexpr float kPi = 3.14159274f;
    Bank b{};
    for (int i = 0; i < kTaps; i++) {
        const float x = static_cast<float>(kCenter - i) + offset;
        const float sinc = x == 0 ? 1.0f : std::sin(kPi * x) / (kPi * x);
        const float w = x / static_cast<float>(kTaps) + 0.5f;
        constexpr float a = 0.18f;
        const float window = (0.5f - 0.5f * a) + -0.5f * std::cos(2 * kPi * w) + (0.5f * a) * std::cos(4 * kPi * w);
        b[i] = sinc * window;
    }
    return b;
}

// banks()[k]: the bank for offset k/6 (k = 1..5; 0 is unused: phase 0 outputs the center tap as is).
inline const std::array<Bank, 6>& banks() {
    static const std::array<Bank, 6> b = [] {
        std::array<Bank, 6> r{};
        for (int k = 1; k < 6; k++) r[k] = make_bank(static_cast<float>(k) / 6.0f);
        return r;
    }();
    return b;
}

inline float filter(const ar::UpsamplerBufferState& s, const Bank& b) {
    float sum = 0.0f;
    for (int i = 0; i < kTaps; i++) sum += b[i] * s.History[i];
    return sum;
}

inline void push(ar::UpsamplerBufferState& s, float v) {
    std::memmove(s.History.data(), s.History.data() + 1, sizeof(float) * (kTaps - 1));
    s.History[kTaps - 1] = v;
}

}  // namespace upsampler

// Upsamples one channel's frame: `in_count` input samples (40, 80 or 160 for 8, 16 or 32 kHz at 5 ms) to `out_count` samples.
// Each output phase uses a fixed bank; phase 0 takes in a new input sample (1.5x also takes one at phase 2).
inline void upsample(float* out, const float* in, int out_count, int in_count, ar::UpsamplerBufferState& s) {
    using namespace upsampler;
    if (!s.Initialized) {
        if (in_count == 40) s.Scale = 6.0f;
        else if (in_count == 80) s.Scale = 3.0f;
        else if (in_count == 160) s.Scale = 1.5f;
        else NXAUDREN_FATAL("upsample: the input must be 40, 80 or 160 samples");  // as the port
        s.Initialized = true;
    }
    const auto& b = banks();
    // Phase -> bank index (0: the input's center tap) and whether that phase takes a new input first.
    struct Step {
        int8_t bank;
        bool take;
    };
    static constexpr Step k6[6] = {{0, true}, {1, false}, {2, false}, {3, false}, {4, false}, {5, false}};
    static constexpr Step k3[3] = {{0, true}, {2, false}, {4, false}};
    static constexpr Step k15[3] = {{0, true}, {4, false}, {2, true}};
    const Step* steps;
    int phases;
    if (s.Scale == 6.0f) steps = k6, phases = 6;
    else if (s.Scale == 3.0f) steps = k3, phases = 3;
    else if (s.Scale == 1.5f) steps = k15, phases = 3;
    else NXAUDREN_FATAL("upsample: unsupported scale");
    int next = 0;
    for (int i = 0; i < out_count; i++) {
        const Step st = steps[s.Phase];
        if (st.take) push(s, in[next++]);
        out[i] = st.bank == 0 ? s.History[kCenter] : filter(s, b[st.bank]);
        s.Phase = (s.Phase + 1) % phases;
    }
}

// The final mix to the device: input k of `inputs` (buffer pointers) goes to channel k. A 5.1 device fed fewer inputs gets silent
// extra channels; a stereo device fed 6 gets the first two (the renderer down-mixes before this when it should).
inline void device_sink(ar::IHardwareDevice& dev, const float* const* inputs, uint32_t input_count, uint32_t samples,
                        std::vector<int16_t>& scratch) {
    if (dev.GetSampleRate() != 48000) NXAUDREN_FATAL("device sink: a device at another sample rate is not supported");  // as the port
    const uint32_t channels = dev.GetChannelCount();
    const uint32_t used = std::min(channels, input_count);
    const uint32_t stride = used != channels && channels == 6 ? channels : used;
    if (stride == 0) return;  // a sink with no inputs: nothing to send (the port hands the device 0 channels, which divides by zero)
    scratch.assign(static_cast<size_t>(stride) * samples, int16_t{0});
    for (uint32_t c = 0; c < used; c++) {
        const float* in = inputs[c];
        for (uint32_t s = 0; s < samples; s++) {
            const float v = in[s];
            scratch[c + static_cast<size_t>(s) * stride] = v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v != v ? 0 : static_cast<int16_t>(v);
        }
    }
    dev.AppendBuffer(ar::Span<const int16_t>(scratch.data(), scratch.size()), stride);
}

}  // namespace nxrt::audio_native
