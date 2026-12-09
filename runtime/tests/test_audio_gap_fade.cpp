// SPDX-License-Identifier: GPL-3.0-or-later
// The output's gap fades (src/services/audio_gap_fade.h): audio that arrives in time passes through unchanged, 2 ms late; the first
// 2 ms after a start or a gap fade in from zero; a gap starts with the held 2 ms faded to zero.
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "../src/services/audio_gap_fade.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_gap_fade)

using nxrt::audio::GapFade;

namespace {
std::vector<int16_t> tone(uint32_t frames, uint32_t ch, uint32_t start) {
    std::vector<int16_t> v(static_cast<size_t>(frames) * ch);
    for (uint32_t f = 0; f < frames; f++)
        for (uint32_t c = 0; c < ch; c++) v[f * ch + c] = static_cast<int16_t>(((start + f) * 37 + c * 1000) % 20000 + 5000);
    return v;
}
}  // namespace

NXTEST(audio_in_time_passes_through_unchanged_after_the_fade_in) {
    for (uint32_t ch : {2u, 6u}) {
        GapFade g;
        g.reset(ch);
        std::vector<int16_t> played, out;
        uint32_t written = 0;
        for (int i = 0; i < 50; i++) {
            const uint32_t n = 240;
            const std::vector<int16_t> in = tone(n, ch, written);
            written += n;
            const uint32_t got = g.push(in.data(), n, out);
            CHECK_EQ(static_cast<size_t>(got) * ch, out.size());
            played.insert(played.end(), out.begin(), out.end());
        }
        CHECK_EQ(played.size(), static_cast<size_t>(written - GapFade::kHoldFrames) * ch);
        CHECK_EQ(g.held_frames(), GapFade::kHoldFrames);
        const std::vector<int16_t> all = tone(written, ch, 0);
        // The first kHoldFrames ramp up from near zero; everything after is the input, sample for sample.
        CHECK(std::abs(played[0]) < all[0] / 50 + 1);
        for (uint32_t f = 1; f < GapFade::kHoldFrames; f++) CHECK(std::abs(played[f * ch]) <= std::abs(all[f * ch]));
        bool same = true;
        for (size_t i = static_cast<size_t>(GapFade::kHoldFrames) * ch; i < played.size(); i++) same &= played[i] == all[i];
        CHECK(same);
    }
}

NXTEST(a_gap_fades_out_then_the_next_audio_fades_in) {
    const uint32_t ch = 2;
    GapFade g;
    g.reset(ch);
    std::vector<int16_t> out;
    std::vector<int16_t> in = tone(1000, ch, 0);
    g.push(in.data(), 1000, out);
    const uint32_t n = g.drain_faded(out);
    REQUIRE(n == GapFade::kHoldFrames);
    const std::vector<int16_t> all = tone(1000, ch, 0);
    const size_t at = (1000 - GapFade::kHoldFrames) * ch;
    // Faded: never louder than the input, ending near zero, and the first frame close to the input.
    for (uint32_t f = 0; f < n; f++) CHECK(std::abs(out[f * ch]) <= std::abs(all[at + f * ch]));
    CHECK(std::abs(out[(n - 1) * ch]) < 300);
    CHECK(std::abs(out[0]) > all[at] * 9 / 10);
    CHECK_EQ(g.held_frames(), 0u);
    CHECK_EQ(g.drain_faded(out), 0u);  // nothing more to drain
    // After the gap: fade in again.
    in = tone(500, ch, 5000);
    const uint32_t got = g.push(in.data(), 500, out);
    REQUIRE(got == 500 - GapFade::kHoldFrames);
    CHECK(std::abs(out[0]) < in[0] / 50 + 1);
    CHECK_EQ(out[GapFade::kHoldFrames * ch], in[GapFade::kHoldFrames * ch]);
}

NXTEST(small_writes_keep_the_fade_in_going_across_writes) {
    const uint32_t ch = 2;
    GapFade g;
    g.reset(ch);
    std::vector<int16_t> played, out;
    for (uint32_t i = 0; i < 20; i++) {
        const std::vector<int16_t> in = tone(30, ch, i * 30);
        g.push(in.data(), 30, out);
        played.insert(played.end(), out.begin(), out.end());
    }
    const std::vector<int16_t> all = tone(600, ch, 0);
    REQUIRE(played.size() == (600 - GapFade::kHoldFrames) * ch);
    for (uint32_t f = 0; f < GapFade::kHoldFrames; f++) {
        const int expect = static_cast<int>(static_cast<float>(all[f * ch]) * (static_cast<float>(f + 1) / (GapFade::kHoldFrames + 1)));
        CHECK_EQ(static_cast<int>(played[f * ch]), expect);
    }
    for (size_t i = GapFade::kHoldFrames * ch; i < played.size(); i++) CHECK_EQ(played[i], all[i]);
}
