// SPDX-License-Identifier: GPL-3.0-or-later
// Fades over gaps in the output ([audio] gap_fades, off by default; used by the XAudio2 sink, audio_xaudio2.cpp). When the game's
// audio stops arriving in time (a hitch, a load, the first slow frame at start), the device runs dry and the sound stops mid-waveform,
// which is heard as a click; when it starts again, it jumps from silence to mid-waveform, a second click. Here the last `hold` frames
// (2 ms at 48 kHz) of what was written are kept back: when the device runs dry, that held tail is played faded to zero, so the gap
// starts smoothly; the first `hold` frames after a gap (and after the device opens) are faded in from zero. Audio that arrives in
// time passes through unchanged, 2 ms later. Pure code (no Windows), tested in tests/test_audio_gap_fade.cpp.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace nxrt::audio {

class GapFade {
  public:
    static constexpr uint32_t kHoldFrames = 96;  // 2 ms at 48 kHz

    // Starts over for a stream of `channels` channels: no held tail, and the next frames fade in.
    void reset(uint32_t channels) {
        channels_ = channels;
        tail_.clear();
        fade_in_pos_ = 0;
    }

    uint32_t held_frames() const { return channels_ ? static_cast<uint32_t>(tail_.size() / channels_) : 0; }

    // Takes `frames` new frames. `out` gets what can be played now: the held tail and the new frames, minus the last kHoldFrames,
    // which are kept as the new tail. Frames after a gap (or after reset) are faded in. Returns the frames put in `out`.
    uint32_t push(const int16_t* pcm, uint32_t frames, std::vector<int16_t>& out) {
        out.clear();
        if (channels_ == 0) return 0;
        const size_t ch = channels_;
        out.insert(out.end(), tail_.begin(), tail_.end());
        out.insert(out.end(), pcm, pcm + static_cast<size_t>(frames) * ch);
        const uint32_t total = static_cast<uint32_t>(out.size() / ch);
        const uint32_t keep = std::min(total, kHoldFrames);
        const uint32_t ready = total - keep;
        tail_.assign(out.begin() + static_cast<ptrdiff_t>(ready) * ch, out.end());
        out.resize(static_cast<size_t>(ready) * ch);
        fade_in(out.data(), ready);
        return ready;
    }

    // The device ran dry: `out` gets the held tail faded to zero (frames returned; 0 when nothing is held), and what comes next fades in.
    uint32_t drain_faded(std::vector<int16_t>& out) {
        out.clear();
        if (channels_ == 0) return 0;
        const size_t ch = channels_;
        const uint32_t n = static_cast<uint32_t>(tail_.size() / ch);
        out.swap(tail_);
        tail_.clear();
        fade_in(out.data(), n);  // a tail that is itself still fading in keeps its ramp up
        for (uint32_t f = 0; f < n; f++) {
            const float g = static_cast<float>(n - f) / static_cast<float>(n + 1);  // never 1 at the first frame, 0 after the last
            for (size_t c = 0; c < ch; c++) out[f * ch + c] = static_cast<int16_t>(static_cast<float>(out[f * ch + c]) * g);
        }
        fade_in_pos_ = 0;
        return n;
    }

  private:
    void fade_in(int16_t* pcm, uint32_t frames) {
        const size_t ch = channels_;
        for (uint32_t f = 0; f < frames && fade_in_pos_ < kHoldFrames; f++, fade_in_pos_++) {
            const float g = static_cast<float>(fade_in_pos_ + 1) / static_cast<float>(kHoldFrames + 1);
            for (size_t c = 0; c < ch; c++) pcm[f * ch + c] = static_cast<int16_t>(static_cast<float>(pcm[f * ch + c]) * g);
        }
    }

    uint32_t channels_ = 0;
    std::vector<int16_t> tail_;
    uint32_t fade_in_pos_ = 0;  // frames faded in since the last gap; kHoldFrames: done
};

}  // namespace nxrt::audio
