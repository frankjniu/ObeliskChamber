// SPDX-License-Identifier: GPL-3.0-or-later
// Our own aux send/return, capture and circular buffer sink (src/services/audio_native/aux_io.h) against the Ryujinx.Audio port's
// AuxiliaryBufferCommand, CaptureBufferCommand and CircularBufferSinkCommand, bit for bit: mix buffers, rings and info blocks after each
// step, with random ring sizes (including 0), offsets at and past the ring end, update counts, missing rings, disabled steps and
// out-of-range samples. Guest addresses are host addresses in this test, as in the port's own tests.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "../src/services/audio_native/aux_io.h"
#include "../src/services/audren/Dsp/Command/AuxiliaryBufferCommand.h"
#include "../src/services/audren/Dsp/Command/CaptureBufferCommand.h"
#include "../src/services/audren/Dsp/Command/CircularBufferSinkCommand.h"
#include "../src/services/audren/Dsp/Command/CommandList.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_aux)

namespace an = nxrt::audio_native;
namespace ar = nxrt::audren;

namespace {

constexpr int N = 240, kBufs = 6;

uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

float rnd_sample(std::mt19937& r) {
    switch (r() % 6) {
        case 0: return static_cast<float>(static_cast<int32_t>(r() % 65536) - 32768);
        case 1: return (static_cast<float>(r() % 2000001) - 1000000.0f) / 37.0f;
        case 2: return static_cast<float>(static_cast<int32_t>(r() % 7) - 3) + 0.5f;
        case 3: return r() % 2 ? 3.0e9f : -3.0e9f;
        case 4: return r() % 3 ? NAN : (r() % 2 ? INFINITY : -INFINITY);
        default: return 0.0f;
    }
}

bool same_floats(const std::vector<float>& a, const std::vector<float>& b) {
    for (size_t i = 0; i < a.size(); i++)
        if (bits(a[i]) != bits(b[i])) return false;
    return true;
}

template <class T>
bool same_bytes(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0;
}

void rnd_info(std::mt19937& r, an::RingInfo& i, uint32_t size) {
    std::memset(&i, 0, sizeof(i));
    i.read_offset = size ? r() % (size + 2) : r() % 3;
    i.write_offset = size ? r() % (size + 2) : r() % 3;
    i.lost_samples = r() % 4 ? r() % 1000 : r();
    i.total_samples = r() % 4 ? r() % 5000 : r();
    if (size && r() % 6 == 0) i.read_offset = size;   // exactly at the end: accepted, wraps on update
    if (size && r() % 6 == 0) i.write_offset = size;
}

}  // namespace

NXTEST(native_aux_send_return_matches_the_port) {
    std::mt19937 r(8);
    int checked = 0;
    for (int iter = 0; iter < 4000; iter++) {
        const uint32_t size = r() % 5 == 0 ? 0 : 1 + r() % 1200;
        const uint32_t ring_len = std::max<uint32_t>(size, 1);
        const bool has_send = r() % 8 != 0, has_ret = r() % 8 != 0;
        std::vector<float> bufs(kBufs * N);
        for (auto& v : bufs) v = rnd_sample(r);
        std::vector<int32_t> send_ring(ring_len), ret_ring(ring_len);
        for (auto& v : send_ring) v = static_cast<int32_t>(r());
        for (auto& v : ret_ring) v = static_cast<int32_t>(r() % 70000) - 35000;
        std::vector<an::RingInfo> infos(2);
        rnd_info(r, infos[0], size);
        rnd_info(r, infos[1], size);
        const uint32_t offset = r() % 3 ? (r() % 3 ? 0 : r() % 4) : r() % (size + 3);
        const uint32_t update = r() % 4 ? N : (r() % 2 ? 0 : r() % (size + 1));
        const bool enabled = r() % 6 != 0;
        const int in = static_cast<int>(r() % kBufs), out = r() % 4 ? static_cast<int>(r() % kBufs) : in;

        auto pb = bufs;
        auto ps = send_ring, pr = ret_ring;
        auto pi = infos;
        ar::AuxiliaryBufferAddresses addrs{};
        addrs.send_buffer_info = reinterpret_cast<uint64_t>(&pi[0]);
        addrs.return_buffer_info = reinterpret_cast<uint64_t>(&pi[1]);
        ar::CommandList list(ar::Span<float>(pb.data(), pb.size()), N, 48000, kBufs, 0);
        ar::AuxiliaryBufferCommand cmd;
        cmd.Initialize(0, static_cast<uint8_t>(in), static_cast<uint8_t>(out), addrs, enabled, size,
                       has_send ? reinterpret_cast<uint64_t>(ps.data()) : 0, has_ret ? reinterpret_cast<uint64_t>(pr.data()) : 0, update,
                       offset, 0);
        cmd.Process(list);

        an::aux_process(bufs.data() + out * N, bufs.data() + in * N, N, enabled, &infos[0], &infos[1], has_send ? send_ring.data() : nullptr,
                        has_ret ? ret_ring.data() : nullptr, size, offset, update);
        const bool ok = same_floats(pb, bufs) && same_bytes(ps, send_ring) && same_bytes(pr, ret_ring) && same_bytes(pi, infos);
        CHECK(ok);
        if (!ok) {
            std::printf("aux iter %d size %u offset %u update %u enabled %d in %d out %d\n", iter, size, offset, update, enabled, in, out);
            return;
        }
        checked++;
    }
    CHECK_EQ(checked, 4000);
}

NXTEST(native_capture_matches_the_port) {
    std::mt19937 r(9);
    int checked = 0;
    for (int iter = 0; iter < 4000; iter++) {
        const uint32_t size = r() % 5 == 0 ? 0 : 1 + r() % 1200;
        const uint32_t ring_len = std::max<uint32_t>(size, 1);
        const bool has_ring = r() % 8 != 0;
        std::vector<float> bufs(kBufs * N);
        for (auto& v : bufs) v = rnd_sample(r);
        std::vector<int32_t> ring(ring_len);
        for (auto& v : ring) v = static_cast<int32_t>(r());
        // The game's header (cpu info, then a second 0x40 block), then ours right after it, as the port addresses them.
        std::vector<an::RingInfo> infos(3);
        rnd_info(r, infos[0], size);
        rnd_info(r, infos[1], size);
        rnd_info(r, infos[2], size);
        if (r() % 3 == 0) infos[2].total_samples = infos[0].total_samples + size + r() % 10;  // force the lost-count path
        if (r() % 5 == 0) infos[2].lost_samples = infos[0].lost_samples - 1 - r() % 3;           // and its wrap
        const uint32_t offset = r() % 3 ? (r() % 3 ? 0 : r() % 4) : r() % (size + 3);
        const uint32_t update = r() % 4 ? N : (r() % 2 ? 0 : r() % (size + 1));
        const bool enabled = r() % 6 != 0;
        const int in = static_cast<int>(r() % kBufs);

        auto pb = bufs;
        auto pring = ring;
        auto pi = infos;
        ar::CommandList list(ar::Span<float>(pb.data(), pb.size()), N, 48000, kBufs, 0);
        ar::CaptureBufferCommand cmd;
        cmd.Initialize(0, static_cast<uint8_t>(in), reinterpret_cast<uint64_t>(&pi[0]), enabled, size,
                       has_ring ? reinterpret_cast<uint64_t>(pring.data()) : 0, update, offset, 0);
        cmd.Process(list);

        an::capture_process(bufs.data() + in * N, N, enabled, &infos[0], &infos[2], has_ring ? ring.data() : nullptr, size, offset, update);
        const bool ok = same_floats(pb, bufs) && same_bytes(pring, ring) && same_bytes(pi, infos);
        CHECK(ok);
        if (!ok) {
            std::printf("capture iter %d size %u offset %u update %u enabled %d\n", iter, size, offset, update, enabled);
            return;
        }
        checked++;
    }
    CHECK_EQ(checked, 4000);
}

namespace {
struct FakeAddressInfo {
    uint64_t address;
    uint64_t GetReference(bool) const { return address; }
};
}  // namespace

NXTEST(native_circular_sink_matches_the_port) {
    std::mt19937 r(10);
    int checked = 0;
    for (int iter = 0; iter < 3000; iter++) {
        const uint32_t inputs = 1 + r() % 6;
        const uint32_t size = r() % 6 == 0 ? 0 : static_cast<uint32_t>((1 + r() % 12) * N * 2 + (r() % 3 == 0 ? r() % 7 * 2 : 0));
        std::vector<uint8_t> ring(size + 2 * N * 2 + 16), mine;
        for (auto& v : ring) v = static_cast<uint8_t>(r());
        mine = ring;
        std::vector<float> bufs(kBufs * N);
        for (auto& v : bufs) v = rnd_sample(r);
        ar::CircularBufferParameter p{};
        p.buffer_size = size;
        p.input_count = inputs;
        const float* ins[6];
        for (uint32_t i = 0; i < inputs; i++) {
            p.input[i] = static_cast<uint8_t>(r() % kBufs);
            ins[i] = bufs.data() + p.input[i] * N;
        }
        const uint32_t cur = size ? static_cast<uint32_t>(r() % (size / 2 + 1)) * 2 : 0;
        FakeAddressInfo info{reinterpret_cast<uint64_t>(ring.data())};
        auto pb = bufs;
        ar::CommandList list(ar::Span<float>(pb.data(), pb.size()), N, 48000, kBufs, 0);
        ar::CircularBufferSinkCommand cmd;
        cmd.Initialize(0, p, info, cur, 0);
        cmd.Process(list);
        an::circular_sink(mine.data(), size, cur, ins, inputs, N);
        const bool ok = same_bytes(ring, mine);
        CHECK(ok);
        if (!ok) {
            std::printf("sink iter %d size %u cur %u inputs %u\n", iter, size, cur, inputs);
            return;
        }
        checked++;
    }
    CHECK_EQ(checked, 3000);
}
