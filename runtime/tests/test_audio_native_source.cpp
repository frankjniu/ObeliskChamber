// SPDX-License-Identifier: GPL-3.0-or-later
// Our own voice data source (src/services/audio_native/voice_source.h) against the Ryujinx.Audio port
// (src/services/audren/Dsp/DataSourceHelper.h): random voices (PCM16, float, ADPCM; mono or interleaved; any rate and pitch; all three
// resampler qualities; both decoding flags; looping, loop parts, end of stream, missing buffers) rendered for many 240-sample frames.
// Every output sample (bit for bit) and every piece of carried state must match after every frame.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "../src/services/audio_native/voice_source.h"
#include "../src/services/audren/Dsp/DataSourceHelper.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_source)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

struct Case {
    std::vector<std::vector<uint8_t>> data;  // one per wave buffer
    std::vector<int16_t> coefs = std::vector<int16_t>(16);
    std::vector<int16_t> ctx[4];
    an::SourceParams p;
    an::WaveBufferDesc wb[4];
};

uint32_t pick(std::mt19937& r, std::initializer_list<uint32_t> v) { return *(v.begin() + r() % v.size()); }

Case make_case(std::mt19937& r) {
    Case c;
    c.p.format = static_cast<an::SourceFormat>(pick(r, {2, 5, 6}));
    c.p.quality = static_cast<an::SrcQuality>(r() % 3);
    c.p.behaviour = static_cast<uint16_t>(r() % 4 == 0 ? r() % 4 : 0);
    c.p.channels = c.p.format == an::SourceFormat::Adpcm ? 1 : 1 + static_cast<int32_t>(r() % 2);
    c.p.channel = static_cast<int32_t>(r() % static_cast<uint32_t>(c.p.channels));
    c.p.rate = pick(r, {48000, 32000, 44100, 22050, 24000, 16000, 96000, 11025, 64000, 63999});  // 64000: ratio 4/3, a curve edge
    c.p.pitch = r() % 3 == 0 ? 1.0f : 0.25f + static_cast<float>(r() % 1000) / 400.0f;
    if (c.p.behaviour & an::kSkipResampling) {  // only meaningful at the output rate (the port overruns otherwise)
        c.p.rate = 48000;
        c.p.pitch = 1.0f;
    }
    for (auto& k : c.coefs) k = static_cast<int16_t>(static_cast<int32_t>(r() % 8192) - 4096);
    c.p.coefs = c.coefs.data();
    c.p.ncoefs = 16;
    c.data.resize(4);
    for (int i = 0; i < 4; i++) {
        const uint32_t samples = 14 * (1 + r() % 300);
        size_t bytes = 0;
        if (c.p.format == an::SourceFormat::Adpcm)
            bytes = samples / 14 * 8;
        else if (c.p.format == an::SourceFormat::Pcm16)
            bytes = samples * 2 * static_cast<uint32_t>(c.p.channels);
        else
            bytes = samples * 4 * static_cast<uint32_t>(c.p.channels);
        c.data[i].resize(bytes + 64);
        if (c.p.format == an::SourceFormat::Float) {
            auto* f = reinterpret_cast<float*>(c.data[i].data());
            for (size_t k = 0; k < (bytes + 64) / 4; k++) f[k] = (static_cast<float>(r() % 20001) - 10000.0f) / (r() % 7 == 0 ? 3000.0f : 10000.0f);
        } else {
            for (auto& b : c.data[i]) b = static_cast<uint8_t>(r());
            if (c.p.format == an::SourceFormat::Adpcm)
                for (uint32_t f = 0; f < samples / 14; f++) c.data[i][f * 8] = static_cast<uint8_t>((r() % 8) << 4 | (r() % 12));
        }
        an::WaveBufferDesc& w = c.wb[i];
        w.buffer = r() % 23 == 0 ? 0 : reinterpret_cast<uint64_t>(c.data[i].data());
        w.buffer_size = static_cast<uint32_t>(bytes);
        w.start = r() % 3 == 0 ? r() % (samples / 2) : 0;
        w.end = w.start + 1 + r() % (samples - w.start);
        if (r() % 2) {
            w.looping = true;
            w.loop_count = r() % 4 == 0 ? -1 : static_cast<int32_t>(r() % 4);
            if (r() % 2) {
                w.loop_start = w.start + r() % (w.end - w.start);
                w.loop_end = r() % 6 == 0 ? w.loop_start : w.loop_start + 1 + r() % (w.end - w.loop_start);  // empty loop part too
            }
        }
        w.end_of_stream = r() % 5 == 0;
        if (c.p.format == an::SourceFormat::Adpcm && r() % 2) {
            // The first word is usually the frame's header byte; now and then a whole random word (the high byte must survive until
            // the next decode, as in the port).
            c.ctx[i] = {r() % 4 ? static_cast<int16_t>(c.data[i][(w.start / 14) * 8]) : static_cast<int16_t>(r()), static_cast<int16_t>(r()),
                        static_cast<int16_t>(r())};
            w.context = reinterpret_cast<uint64_t>(c.ctx[i].data());
        }
    }
    return c;
}

ar::WaveBuffer to_port(const an::WaveBufferDesc& w) {
    ar::WaveBuffer o{};
    o.buffer = w.buffer;
    o.context = w.context;
    o.buffer_size = w.buffer_size;
    o.context_size = w.context ? 6 : 0;
    o.start_sample_offset = w.start;
    o.end_sample_offset = w.end;
    o.loop_start_sample_offset = w.loop_start;
    o.loop_end_sample_offset = w.loop_end;
    o.loop_count = w.loop_count;
    o.looping = w.looping;
    o.is_end_of_stream = w.end_of_stream;
    return o;
}

uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

}  // namespace

NXTEST(native_source_matches_the_port_frame_by_frame) {
  for (int mode = 0; mode < 2; mode++) {  // plain, then [audio] fast_dsp
    an::set_fast_dsp_for_tests(mode == 1);
    std::mt19937 r(777);
    int frames_checked = 0;
    for (int iter = 0; iter < 600; iter++) {
        Case c = make_case(r);
        an::SourceState st;
        ar::VoiceState vs{};
        for (int i = 0; i < 4; i++) st.valid[i] = vs.is_wave_buffer_valid[i] = r() % 9 != 0;
        st.adpcm.header = static_cast<uint8_t>(c.data[0][0]);
        vs.loop_context.pred_scale = st.adpcm.header;
        ar::WaveBuffer pw[4];
        for (int i = 0; i < 4; i++) pw[i] = to_port(c.wb[i]);
        ar::DataSourceHelper::WaveBufferInformation info{};
        info.SourceSampleRate = c.p.rate;
        info.Pitch = c.p.pitch;
        info.ExtraParameter = reinterpret_cast<uint64_t>(c.coefs.data());
        info.ExtraParameterSize = 32;
        info.ChannelIndex = c.p.channel;
        info.ChannelCount = c.p.channels;
        info.DecodingBehaviour = static_cast<ar::DecodingBehaviour>(c.p.behaviour);
        info.SrcQuality = static_cast<ar::SampleRateConversionQuality>(c.p.quality);
        info.SampleFormat = static_cast<ar::SampleFormat>(c.p.format);
        for (int f = 0; f < 40; f++) {
            float a[240], b[240];
            for (int i = 0; i < 240; i++) a[i] = b[i] = static_cast<float>(i) * 0.5f;  // same junk: some paths leave parts alone
            ar::DataSourceHelper::ProcessWaveBuffers(ar::Span<float>(a, 240), info, ar::Span<ar::WaveBuffer>(pw, 4), vs, 48000, 240);
            an::render_source(b, 240, 48000, c.p, c.wb, st);
            for (int i = 0; i < 240; i++) CHECK_EQ(bits(b[i]), bits(a[i]));
            CHECK_EQ(st.played, vs.played_sample_count);
            CHECK_EQ(st.offset, vs.offset);
            CHECK_EQ(st.index, vs.wave_buffer_index);
            CHECK_EQ(st.consumed, vs.wave_buffer_consumed);
            CHECK_EQ(st.loops, vs.loop_count);
            CHECK_EQ(bits(st.fraction), bits(vs.fraction));
            for (int i = 0; i < 4; i++) CHECK_EQ(st.valid[i], vs.is_wave_buffer_valid[i]);
            for (int i = 0; i < 8; i++) CHECK_EQ(st.history[i], vs.pitch[i]);
            if (c.p.format == an::SourceFormat::Adpcm) {
                CHECK_EQ(st.adpcm.header, vs.loop_context.pred_scale);
                CHECK_EQ(st.adpcm.hist0, vs.loop_context.history0);
                CHECK_EQ(st.adpcm.hist1, vs.loop_context.history1);
            }
            frames_checked++;
            // Now and then the game queues a fresh buffer into a finished slot.
            if (r() % 6 == 0)
                for (int i = 0; i < 4; i++)
                    if (!st.valid[i]) {
                        st.valid[i] = vs.is_wave_buffer_valid[i] = true;
                        break;
                    }
        }
    }
    CHECK(frames_checked == 600 * 40);
  }
    an::set_fast_dsp_for_tests(false);
}

// ----- [audio] fast_dsp: the fast path against the plain one -----

namespace {

// Voices like the game's (PCM16 and ADPCM at 32, 44.1 and 48 kHz, default quality, pitch 1 or not) plus the edges: short buffers, data
// that ends before the buffer's end sample, ADPCM data cut inside a frame, loops and loop parts, several buffers, up to six channels,
// a carried fraction at the steady-state edges, other qualities and formats (the fast path hands those to the plain one).
Case make_fast_case(std::mt19937& r) {
    Case c;
    c.p.format = static_cast<an::SourceFormat>(r() % 10 == 0 ? 5 : pick(r, {2, 6}));
    c.p.quality = r() % 8 == 0 ? static_cast<an::SrcQuality>(1 + r() % 2) : an::SrcQuality::Default;
    c.p.behaviour = static_cast<uint16_t>(r() % 6 == 0 ? r() % 4 : 0);
    c.p.channels = c.p.format == an::SourceFormat::Adpcm ? 1 : 1 + static_cast<int32_t>(r() % (r() % 2 ? 2 : 6));
    c.p.channel = static_cast<int32_t>(r() % static_cast<uint32_t>(c.p.channels));
    c.p.rate = r() % 6 == 0 ? pick(r, {22050, 16000, 96000, 64000, 63999, 24000}) : pick(r, {32000, 44100, 48000, 48000});
    c.p.pitch = r() % 2 ? 1.0f : r() % 3 == 0 ? 0.25f + static_cast<float>(r() % 1000) / 400.0f : 0.9f + static_cast<float>(r() % 200) / 1000.0f;
    for (auto& k : c.coefs) k = static_cast<int16_t>(r() % 5 == 0 ? static_cast<int32_t>(static_cast<int16_t>(r())) : static_cast<int32_t>(r() % 8192) - 4096);
    c.p.coefs = c.coefs.data();
    c.p.ncoefs = r() % 10 == 0 ? r() % 16 : 16;
    c.data.resize(4);
    for (int i = 0; i < 4; i++) {
        const bool tiny = r() % 4 == 0;
        const uint32_t samples = tiny ? 1 + r() % 40 : 14 * (1 + r() % 400);
        size_t bytes = 0;
        if (c.p.format == an::SourceFormat::Adpcm)
            bytes = (samples + 13) / 14 * 8;
        else if (c.p.format == an::SourceFormat::Pcm16)
            bytes = samples * 2 * static_cast<uint32_t>(c.p.channels);
        else
            bytes = samples * 4 * static_cast<uint32_t>(c.p.channels);
        c.data[i].resize(bytes + 64);
        if (c.p.format == an::SourceFormat::Float) {
            auto* f = reinterpret_cast<float*>(c.data[i].data());
            for (size_t k = 0; k < (bytes + 64) / 4; k++) f[k] = (static_cast<float>(r() % 20001) - 10000.0f) / (r() % 7 == 0 ? 3000.0f : 10000.0f);
        } else {
            for (auto& b : c.data[i]) b = static_cast<uint8_t>(r());
            if (c.p.format == an::SourceFormat::Adpcm)
                for (size_t f = 0; f * 8 < bytes; f++) c.data[i][f * 8] = static_cast<uint8_t>((r() % 8) << 4 | (r() % 12));
        }
        an::WaveBufferDesc& w = c.wb[i];
        w.buffer = r() % 40 == 0 ? 0 : reinterpret_cast<uint64_t>(c.data[i].data());
        w.buffer_size = static_cast<uint32_t>(bytes);
        if (c.p.format == an::SourceFormat::Adpcm && r() % 5 == 0) w.buffer_size -= static_cast<uint32_t>(r() % std::min<size_t>(bytes, 9));
        w.start = r() % 3 == 0 ? r() % (samples / 2 + 1) : 0;
        w.end = w.start + 1 + r() % (samples - w.start);
        if (r() % 8 == 0) w.end += r() % 30;  // the end sample past the data (ADPCM stops at the data's end)
        if (r() % 2) {
            w.looping = true;
            w.loop_count = r() % 4 == 0 ? -1 : static_cast<int32_t>(r() % 4);
            if (r() % 2) {
                w.loop_start = w.start + r() % (w.end - w.start);
                w.loop_end = r() % 6 == 0 ? w.loop_start : w.loop_start + 1 + r() % (w.end - w.loop_start);
            }
        }
        w.end_of_stream = r() % 5 == 0;
        if (c.p.format == an::SourceFormat::Adpcm && r() % 2) {
            c.ctx[i] = {r() % 4 ? static_cast<int16_t>(c.data[i][(w.start / 14) * 8]) : static_cast<int16_t>(r()), static_cast<int16_t>(r()),
                        static_cast<int16_t>(r())};
            w.context = reinterpret_cast<uint64_t>(c.ctx[i].data());
        }
    }
    return c;
}

void check_same_state(const an::SourceState& a, const an::SourceState& b) {
    CHECK_EQ(bits(a.fraction), bits(b.fraction));
    CHECK_EQ(a.index, b.index);
    CHECK_EQ(a.offset, b.offset);
    CHECK_EQ(a.played, b.played);
    CHECK_EQ(a.consumed, b.consumed);
    CHECK_EQ(a.loops, b.loops);
    for (int i = 0; i < 4; i++) CHECK_EQ(a.valid[i], b.valid[i]);
    for (int i = 0; i < 8; i++) CHECK_EQ(a.history[i], b.history[i]);
    CHECK_EQ(a.adpcm.header, b.adpcm.header);
    CHECK_EQ(a.adpcm.hist0, b.adpcm.hist0);
    CHECK_EQ(a.adpcm.hist1, b.adpcm.hist1);
}

float start_fraction(std::mt19937& r) {
    switch (r() % 8) {
        case 0: return 1e-9f;          // fraction + 1 rounds to 1: the first step moves the phase
        case 1: return 0.99999994f;    // fraction + 1 rounds to 2: the first step moves two samples
        case 2: return 0.5f + 1e-8f;
        case 3: return static_cast<float>(r() % 1000000) / 1000000.0f;
        default: return 0.0f;
    }
}

}  // namespace

NXTEST(fast_source_matches_plain) {
    std::mt19937 r(2026);
    int64_t frames = 0;
    for (int iter = 0; iter < 3000; iter++) {
        Case c = make_fast_case(r);
        an::SourceState sa;
        for (int i = 0; i < 4; i++) sa.valid[i] = r() % 9 != 0;
        sa.adpcm.header = static_cast<int16_t>(r() % 4 == 0 ? static_cast<int16_t>(r()) : static_cast<int16_t>(static_cast<uint8_t>(r())));
        sa.adpcm.hist0 = static_cast<int16_t>(r());
        sa.adpcm.hist1 = static_cast<int16_t>(r());
        sa.fraction = start_fraction(r);
        for (auto& h : sa.history) h = r() % 2 ? static_cast<int16_t>(r()) : 0;
        an::SourceState sb = sa;
        const uint32_t target = r() % 10 == 0 ? 32000 : 48000;
        for (int f = 0; f < 50; f++) {
            const int32_t count = r() % 5 == 0 ? 1 + static_cast<int32_t>(r() % 300) : 240;
            float a[300], b[300];
            for (int i = 0; i < 300; i++) a[i] = b[i] = static_cast<float>(i) * 0.5f;
            int16_t* scratch = an::source_detail::scratch();  // stale data the fast path must not read
            for (int32_t i = 0; i < an::source_detail::kTemp; i++) scratch[i] = static_cast<int16_t>(0x7A5B + i * 77);
            an::render_source_plain(a, count, target, c.p, c.wb, sa);
            for (int32_t i = 0; i < an::source_detail::kTemp; i++) scratch[i] = static_cast<int16_t>(0x3C1D - i * 131);
            an::render_source_fast(b, count, target, c.p, c.wb, sb);
            CHECK(std::memcmp(a, b, sizeof(a)) == 0);
            check_same_state(sa, sb);
            frames++;
            if (r() % 5 == 0)
                for (int i = 0; i < 4; i++)
                    if (!sa.valid[i]) {
                        sa.valid[i] = sb.valid[i] = true;
                        break;
                    }
            if (r() % 25 == 0) c.p.pitch = r() % 2 ? 1.0f : 0.5f + static_cast<float>(r() % 1000) / 1000.0f;  // the game bends pitch
        }
    }
    CHECK(frames == 3000 * 50);
}

// Not a check: plain and fast path times for the voices the game plays most (5 ms frames, default quality, looping buffers).
NXTEST(fast_source_timing) {
    // Timing only (no pass/fail); off unless NXRT_AUDIO_TIMING is set, so CI stays quick.
    if (!std::getenv("NXRT_AUDIO_TIMING")) return;
    struct Kind {
        const char* name;
        an::SourceFormat format;
        uint32_t rate;
    };
    const Kind kinds[] = {{"PCM16 48 kHz (native rate)", an::SourceFormat::Pcm16, 48000},
                          {"ADPCM 48 kHz (native rate)", an::SourceFormat::Adpcm, 48000},
                          {"ADPCM 32 kHz (resampled)", an::SourceFormat::Adpcm, 32000},
                          {"PCM16 44.1 kHz (resampled)", an::SourceFormat::Pcm16, 44100}};
    std::mt19937 r(5);
    for (const Kind& k : kinds) {
        Case c;
        c.p.format = k.format;
        c.p.rate = k.rate;
        for (auto& v : c.coefs) v = static_cast<int16_t>(static_cast<int32_t>(r() % 8192) - 4096);
        c.p.coefs = c.coefs.data();
        c.p.ncoefs = 16;
        c.data.resize(1);
        const uint32_t samples = 14 * 4000;
        c.data[0].resize(k.format == an::SourceFormat::Adpcm ? samples / 14 * 8 : samples * 2);
        for (auto& b : c.data[0]) b = static_cast<uint8_t>(r());
        if (k.format == an::SourceFormat::Adpcm)
            for (size_t f = 0; f * 8 < c.data[0].size(); f++) c.data[0][f * 8] = static_cast<uint8_t>((r() % 8) << 4 | (r() % 10));
        c.wb[0].buffer = reinterpret_cast<uint64_t>(c.data[0].data());
        c.wb[0].buffer_size = static_cast<uint32_t>(c.data[0].size());
        c.wb[0].end = samples;
        c.wb[0].looping = true;
        c.wb[0].loop_count = -1;
        double ns[2] = {};
        for (int mode = 0; mode < 2; mode++) {
            an::SourceState st;
            st.valid[0] = true;
            float out[240];
            const int frames = 20000;
            double best = 1e30;
            for (int rep = 0; rep < 5; rep++) {
                const auto t0 = std::chrono::steady_clock::now();
                for (int f = 0; f < frames; f++) (mode ? an::render_source_fast : an::render_source_plain)(out, 240, 48000, c.p, c.wb, st);
                const double t = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / frames;
                best = std::min(best, t);
            }
            ns[mode] = best;
        }
        std::printf("  source timing, %s: plain %.0f ns, fast %.0f ns per 240-sample frame (%.2fx)\n", k.name, ns[0], ns[1], ns[0] / ns[1]);
    }
}
