// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer (replacing the Ryujinx.Audio port in src/services/audren step by step; plan: [audio] census first, then
// shadow mode): DSP-ADPCM decoding.
//
// The format (Nintendo's DSP-ADPCM, publicly documented): frames of 8 bytes, a header byte (high nibble = coefficient pair index,
// low nibble = scale exponent) and 14 signed 4-bit samples, high nibble first. Each sample is
//   out = clamp16((nibble * (2048 << scale) + c0 * hist0 + c1 * hist1 + 1024) >> 11)
// with int32 wrap-around on the products and the sum, as the console's DSP computes it. Positions are sample offsets from the start of
// the data; a decode that starts inside a frame uses the header (and history) carried in the state, like the hardware.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace nxrt::audio_native {

struct AdpcmState {
    int16_t header = 0;  // last pred/scale seen: a frame header byte, or a loop context's whole first word until the next decode
    int16_t hist0 = 0;   // previous sample
    int16_t hist1 = 0;   // the one before
};

namespace adpcm {

constexpr uint32_t kSamplesPerFrame = 14;
constexpr uint32_t kBytesPerFrame = 8;

// Nibble index (from the start of the data) of sample `s`; a frame boundary points at the frame's header nibble.
constexpr uint64_t nibble_of_sample(uint64_t s) {
    const uint64_t frame = s / kSamplesPerFrame, idx = s % kSamplesPerFrame;
    return frame * 16 + (idx ? idx + 2 : 0);
}

inline int32_t wrap_add(int32_t a, int32_t b) { return static_cast<int32_t>(static_cast<uint32_t>(a) + static_cast<uint32_t>(b)); }
inline int32_t wrap_mul(int32_t a, int32_t b) { return static_cast<int32_t>(static_cast<uint32_t>(a) * static_cast<uint32_t>(b)); }

inline int16_t clamp16(int32_t v) { return static_cast<int16_t>(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

}  // namespace adpcm

// Decodes `count` samples starting at sample `pos` of `data` (`size` bytes) into `out`. `coefs` = the coefficient table (normally 16
// values, 8 pairs; `ncoefs` of them); a pair index past the table reads zeros. Stops early at the end of the data. Returns the number of
// samples written.
inline uint32_t decode_adpcm(int16_t* out, const uint8_t* data, size_t size, uint64_t pos, uint32_t count, const int16_t* coefs,
                             size_t ncoefs, AdpcmState& st) {
    using namespace adpcm;
    uint64_t nib = nibble_of_sample(pos);
    int32_t c0 = 0, c1 = 0;
    auto load_coefs = [&] {
        const uint32_t pair = static_cast<uint8_t>(st.header) >> 4;
        c0 = pair * 2 < ncoefs ? coefs[pair * 2] : 0;
        c1 = pair * 2 + 1 < ncoefs ? coefs[pair * 2 + 1] : 0;
    };
    load_coefs();
    uint32_t written = 0;
    while (written < count) {
        if (nib % 16 == 0) {  // frame header
            if (nib / 2 >= size) break;
            st.header = data[nib / 2];
            load_coefs();
            nib += 2;
        }
        if (nib / 2 >= size) break;
        const uint8_t byte = data[nib / 2];
        const int32_t n = (nib & 1) ? static_cast<int32_t>(static_cast<int8_t>(byte << 4)) >> 4 : static_cast<int32_t>(static_cast<int8_t>(byte)) >> 4;
        const int32_t scale = static_cast<int32_t>(2048u << (static_cast<uint8_t>(st.header) & 15));
        const int32_t pred = wrap_add(c0 * st.hist0, c1 * st.hist1);
        const int64_t sum = static_cast<int64_t>(wrap_add(wrap_mul(n, scale), pred)) + 1024;
        const int16_t s = clamp16(static_cast<int32_t>(sum >> 11));
        st.hist1 = st.hist0;
        st.hist0 = s;
        out[written++] = s;
        nib++;
    }
    st.header = static_cast<uint8_t>(st.header);  // a decode keeps only the byte, as the hardware state does
    return written;
}

// decode_adpcm() a frame at a time ([audio] fast_dsp): the same samples, count and state for every input, without the per-sample
// header, bounds and nibble-parity tests. Whole frames run unrolled; a frame cut by the end of the data and a decode that starts or
// stops inside a frame run sample by sample. The arithmetic per sample is decode_adpcm()'s, in the same order.
inline uint32_t decode_adpcm_fast(int16_t* out, const uint8_t* data, size_t size, uint64_t pos, uint32_t count, const int16_t* coefs,
                                  size_t ncoefs, AdpcmState& st) {
    using namespace adpcm;
    uint64_t frame = pos / kSamplesPerFrame;
    uint32_t idx = static_cast<uint32_t>(pos % kSamplesPerFrame);
    int32_t h0 = st.hist0, h1 = st.hist1;
    int16_t header = st.header;
    uint32_t written = 0;
    while (written < count) {
        const uint64_t at = frame * kBytesPerFrame;  // the frame's header byte
        if (idx == 0) {
            if (at >= size) break;
            header = static_cast<int16_t>(data[at]);
        }
        const uint32_t pair = static_cast<uint8_t>(header) >> 4;
        const int32_t c0 = pair * 2 < ncoefs ? coefs[pair * 2] : 0;
        const int32_t c1 = pair * 2 + 1 < ncoefs ? coefs[pair * 2 + 1] : 0;
        const int32_t scale = static_cast<int32_t>(2048u << (static_cast<uint8_t>(header) & 15));
        // Sample j of the frame is in byte at + 1 + j / 2 (high nibble for even j); the ones whose byte is past the data don't exist.
        uint32_t avail = 0;
        if (at + 1 < size) {
            const uint64_t bytes = size - at - 1;
            avail = bytes >= 7 ? kSamplesPerFrame : static_cast<uint32_t>(bytes * 2);
        }
        if (idx >= avail) break;
        const uint32_t stop = static_cast<uint32_t>(std::min<uint64_t>(avail, static_cast<uint64_t>(idx) + (count - written)));
        const uint8_t* b = data + at + 1;
        auto one = [&](int32_t n) {
            // decode_adpcm()'s int32 sum x = n * scale + c0 * hist0 + c1 * hist1 (wrapping), then clamp16((x + 1024) >> 11) in 64 bits.
            // Clamping x to the range that maps to [-32768, 32767] first gives the same sample with no 64-bit step, and only c0 * hist0
            // waits for the previous sample.
            const int32_t x = wrap_add(c0 * h0, wrap_add(wrap_mul(n, scale), c1 * h1));
            const int32_t s = (std::min(std::max(x, -(1 << 26) - 1024), (1 << 26) - 1025) + 1024) >> 11;
            h1 = h0;
            h0 = s;
            out[written++] = static_cast<int16_t>(s);
        };
        if (idx == 0 && stop == kSamplesPerFrame) {
            for (uint32_t k = 0; k < 7; k++) {
                const uint8_t byte = b[k];
                one(static_cast<int32_t>(static_cast<int8_t>(byte)) >> 4);
                one(static_cast<int32_t>(static_cast<int8_t>(byte << 4)) >> 4);
            }
        } else {
            for (uint32_t j = idx; j < stop; j++) {
                const uint8_t byte = b[j / 2];
                one((j & 1) ? static_cast<int32_t>(static_cast<int8_t>(byte << 4)) >> 4
                            : static_cast<int32_t>(static_cast<int8_t>(byte)) >> 4);
            }
        }
        if (stop < kSamplesPerFrame) break;  // count reached, or the data ends inside this frame
        frame++;
        idx = 0;
    }
    st.hist0 = static_cast<int16_t>(h0);
    st.hist1 = static_cast<int16_t>(h1);
    st.header = static_cast<uint8_t>(header);
    return written;
}

}  // namespace nxrt::audio_native
