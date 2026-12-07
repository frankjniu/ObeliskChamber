// SPDX-License-Identifier: GPL-3.0-or-later
// Our own voice data source (src/services/audio_native/voice_source.h) against the Ryujinx.Audio port
// (src/services/audren/Dsp/DataSourceHelper.h): random voices (PCM16, float, ADPCM; mono or interleaved; any rate and pitch; all three
// resampler qualities; both decoding flags; looping, loop parts, end of stream, missing buffers) rendered for many 240-sample frames.
// Every output sample (bit for bit) and every piece of carried state must match after every frame.
#include <cstdint>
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
