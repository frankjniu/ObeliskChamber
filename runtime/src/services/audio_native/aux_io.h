// SPDX-License-Identifier: GPL-3.0-or-later
// Our own audio renderer: the steps that hand mix buffers to the game's own code and back. Aux send/return (the game's CPU effects read
// a ring of int32 samples and write processed ones into a second ring), capture (a ring the game reads) and the circular buffer sink
// (int16 blocks the game reads). Each ring has a 0x40-byte info block (read offset, write offset, lost and total sample counts).
// Pointers here are host pointers; the caller translates the game's addresses. Checked bit for bit against the Ryujinx.Audio port's
// AuxiliaryBufferCommand, CaptureBufferCommand and CircularBufferSinkCommand (tests/test_audio_native_aux.cpp); behaviour as Ryujinx
// (MIT) documented the console's DSP. Quirks kept:
//  - the sent buffer is truncated to integers in place (the mix buffer keeps the truncated values);
//  - a ring offset equal to the ring size is accepted (the copy then starts at 0);
//  - the sink writes each input's samples as one contiguous block, wraps only between blocks, and can write past the end by one block.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace nxrt::audio_native {

struct RingInfo {
    uint32_t read_offset;
    uint32_t write_offset;
    uint32_t lost_samples;
    uint32_t total_samples;
    uint32_t reserved[12];
    // Disabled effect: offsets and total cleared, the lost count kept.
    void reset() {
        read_offset = write_offset = 0;
        total_samples = 0;
    }
};
static_assert(sizeof(RingInfo) == 0x40);

// .NET-style float to int: NaN gives 0, out of range saturates, else truncation.
inline int32_t to_int32_sat(float v) {
    if (v != v) return 0;
    if (v >= 2147483648.0f) return INT32_MAX;
    if (v <= -2147483648.0f) return INT32_MIN;
    return static_cast<int32_t>(v);
}

inline int16_t to_int16_sat(float v) {
    if (v > 32767.0f) return 32767;
    if (v < -32768.0f) return -32768;
    if (v != v) return 0;
    return static_cast<int16_t>(v);
}

// Truncate a buffer to whole numbers in place, as the round trip through int32 does.
inline void truncate_in_place(float* buf, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) buf[i] = static_cast<float>(to_int32_sat(buf[i]));
}

// Copy `count` samples into a ring of `size` int32s starting at `offset + start`; false (nothing copied) when that start is past the
// ring.
inline bool ring_write(int32_t* ring, uint32_t size, uint32_t start, const float* in, uint32_t count) {
    if (start > size) return false;
    uint32_t done = 0;
    while (done != count) {
        const uint32_t k = std::min(size - start, count - done);
        for (uint32_t i = 0; i < k; i++) ring[start + i] = to_int32_sat(in[done + i]);
        start = (start + k) % size;
        done += k;
    }
    return true;
}

inline bool ring_read(float* out, const int32_t* ring, uint32_t size, uint32_t start, uint32_t count) {
    if (start > size) return false;
    uint32_t done = 0;
    while (done != count) {
        const uint32_t k = std::min(size - start, count - done);
        for (uint32_t i = 0; i < k; i++) out[done + i] = static_cast<float>(ring[start + i]);
        start = (start + k) % size;
        done += k;
    }
    return true;
}

// Aux send/return on one mix buffer pair. `send`/`ret`: the two info blocks; `send_ring`/`ret_ring`: the sample rings (null = none).
// `in` is truncated in place; `out` gets the returned samples, or silence when nothing could be read.
inline void aux_process(float* out, float* in, uint32_t n, bool enabled, RingInfo* send, RingInfo* ret, int32_t* send_ring,
                        const int32_t* ret_ring, uint32_t size, uint32_t offset, uint32_t update) {
    if (!enabled) {
        send->reset();
        ret->reset();
        if (out != in) std::memcpy(out, in, n * sizeof(float));
        return;
    }
    truncate_in_place(in, n);
    if (size != 0 && send_ring) {
        if (ring_write(send_ring, size, offset + send->write_offset, in, n) && update != 0)
            send->write_offset = (send->write_offset + update) % size;
    }
    bool got = false;
    if (size != 0 && ret_ring) {
        got = ring_read(out, ret_ring, size, offset + ret->read_offset, n);
        if (got && update != 0) ret->read_offset = (ret->read_offset + update) % size;
    }
    if (!got) std::memset(out, 0, n * sizeof(float));
}

// Capture: `cpu` is the game's info block, `dsp` ours (right after the game's 0x80-byte header).
inline void capture_process(float* in, uint32_t n, bool enabled, const RingInfo* cpu, RingInfo* dsp, int32_t* ring, uint32_t size,
                            uint32_t offset, uint32_t update) {
    if (!enabled) {
        dsp->reset();
        return;
    }
    truncate_in_place(in, n);
    if (size == 0 || !ring) return;
    if (!ring_write(ring, size, offset + dsp->write_offset, in, n)) return;
    if (update == 0) return;
    const uint32_t total_diff = dsp->total_samples - cpu->total_samples;
    if (total_diff >= size) {
        const uint32_t lost_diff = dsp->lost_samples - cpu->lost_samples;
        uint32_t lost = lost_diff + update;
        if (lost_diff > lost) lost = cpu->lost_samples - 1;
        dsp->lost_samples = lost;
    }
    dsp->write_offset = (dsp->write_offset + update) % size;
    dsp->total_samples = total_diff + dsp->write_offset;
}

// Circular buffer sink: each input as a block of n int16 samples at the running byte offset; returns the new offset.
inline uint64_t circular_sink(uint8_t* buffer, uint64_t size_bytes, uint64_t offset, const float* const* in, uint32_t inputs, uint32_t n) {
    if (size_bytes == 0) return offset;
    for (uint32_t i = 0; i < inputs; i++) {
        for (uint32_t s = 0; s < n; s++) {
            const int16_t v = to_int16_sat(in[i][s]);
            std::memcpy(buffer + offset + static_cast<uint64_t>(s) * 2, &v, 2);
        }
        offset += static_cast<uint64_t>(n) * 2;
        if (offset >= size_bytes) offset = 0;
    }
    return offset;
}

}  // namespace nxrt::audio_native
