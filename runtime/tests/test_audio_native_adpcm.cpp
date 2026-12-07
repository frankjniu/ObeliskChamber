// SPDX-License-Identifier: GPL-3.0-or-later
// Our own DSP-ADPCM decoder (src/services/audio_native/adpcm.h) against the Ryujinx.Audio port (src/services/audren/Dsp/AdpcmHelper.h)
// on random streams: every sample and the carried state must match, for whole-stream decodes and for decodes in chunks that start and
// end inside frames (how the renderer decodes 240-sample frames at any pitch).
#include <cstdint>
#include <random>
#include <vector>

#include "../src/services/audio_native/adpcm.h"
#include "../src/services/audren/Dsp/AdpcmHelper.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_adpcm)

namespace {

struct Stream {
    std::vector<uint8_t> data;
    int16_t coefs[16] = {};
    int32_t samples = 0;
};

Stream random_stream(std::mt19937& rng, int32_t frames, bool extreme) {
    Stream s;
    s.samples = frames * 14;
    s.data.resize(static_cast<size_t>(frames) * 8);
    for (auto& b : s.data) b = static_cast<uint8_t>(rng());
    for (int32_t f = 0; f < frames; f++) {
        // Headers: pair index 0..7 mostly; sometimes 8..15 (reads past the table) and scales up to 15.
        const uint32_t pair = (rng() % 16 == 0) ? 8 + rng() % 8 : rng() % 8;
        const uint32_t scale = extreme ? rng() % 16 : rng() % 12;
        s.data[static_cast<size_t>(f) * 8] = static_cast<uint8_t>(pair << 4 | scale);
    }
    for (auto& c : s.coefs) c = static_cast<int16_t>(extreme ? rng() : (static_cast<int32_t>(rng() % 8192) - 4096));
    return s;
}

}  // namespace

NXTEST(native_adpcm_matches_the_port_in_chunks) {
    std::mt19937 rng(1234);
    for (int iter = 0; iter < 400; iter++) {
        const bool extreme = iter % 4 == 3;
        Stream s = random_stream(rng, 1 + static_cast<int32_t>(rng() % 60), extreme);
        nxrt::audren::AdpcmLoopContext ctx{};
        nxrt::audio_native::AdpcmState st{};
        ctx.pred_scale = st.header = static_cast<uint8_t>(rng());
        ctx.history0 = st.hist0 = static_cast<int16_t>(rng());
        ctx.history1 = st.hist1 = static_cast<int16_t>(rng());
        std::vector<int16_t> a(static_cast<size_t>(s.samples)), b(static_cast<size_t>(s.samples));
        int32_t pos = static_cast<int32_t>(rng() % 20);  // may start inside the first frame
        while (pos < s.samples) {
            const int32_t chunk = 1 + static_cast<int32_t>(rng() % 50);
            const int32_t got = nxrt::audren::AdpcmHelper::Decode(
                nxrt::audren::Span<int16_t>(a.data(), a.size()), nxrt::audren::Span<const uint8_t>(s.data.data(), s.data.size()), 0, s.samples,
                pos, chunk, nxrt::audren::Span<const int16_t>(s.coefs, 16), ctx);
            const uint32_t mine = nxrt::audio_native::decode_adpcm(b.data(), s.data.data(), s.data.size(), static_cast<uint64_t>(pos),
                                                                    static_cast<uint32_t>(std::min(chunk, s.samples - pos)), s.coefs, 16, st);
            CHECK_EQ(static_cast<int32_t>(mine), got);
            for (int32_t i = 0; i < got; i++) CHECK_EQ(b[static_cast<size_t>(i)], a[static_cast<size_t>(i)]);
            CHECK_EQ(static_cast<int32_t>(st.header), static_cast<int32_t>(static_cast<uint8_t>(ctx.pred_scale)));
            CHECK_EQ(st.hist0, ctx.history0);
            CHECK_EQ(st.hist1, ctx.history1);
            pos += got;
        }
    }
}
