// SPDX-License-Identifier: GPL-3.0-or-later
// A submission whose commands are thrown away (an exception while it is recorded, or a buffer that the driver does not end): what those commands were to
// bring into the device-local copies of the game's memory is not taken for current there (nvn_gpu_pool.cpp, pool_settle).
#include <cstring>
#include <vector>

#include "pool_copies.h"

NXTEST_GROUP(gfx_nvn_dropped)

using namespace poolcopies;

NXTEST(what_a_dropped_submission_was_to_copy) {
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    uint8_t* p = m.base;
    std::memset(p, 0x11, kBytes);
    for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), 0x11);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    uint8_t v = 0x20;
    for (const How how : {How::Thrown, How::NotEnded}) {
        // the pages that draws wanted
        p += kBytes;
        std::memset(p, ++v, kBytes);
        for (int i = 0; i < 2; ++i) CHECK_EQ(m.drawn(p), int{v});
        std::memset(p, ++v, kBytes);
        CHECK_EQ(m.drawn(p, &copy), int{v});
        CHECK(!copy);
        m.submit(how, [](Frame&) {});
        for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), int{v});
        CHECK(copy);                                    // and it is copied again
        // the pages that a dispatch wanted
        p += kBytes;
        std::memset(p, ++v, kBytes);
        m.submit(how, [&](Frame& f) { CHECK(gpu::mirror_fill(f.cb, reinterpret_cast<uint64_t>(p), kBytes, nullptr)); });
        CHECK_EQ(m.drawn(p), int{v});
        // what was to be written into both
        p += kBytes;
        std::memset(p, ++v, kBytes);
        m.submit(how, [&](Frame& f) {
            const uint64_t at = reinterpret_cast<uint64_t>(p);
            const gpu::MirrorSpan s = gpu::mirror_span(at, kBytes);
            const gpu::BufRef r = gpu::resolve_buffer(at, kBytes);
            REQUIRE(s.buf && r.ok);
            gpu::note_gpu_write(at, kBytes, gpu::kWriteStorage);
            vkCmdFillBuffer(f.cb, s.buf, s.offset, kBytes, 0xeeeeeeee);
            vkCmdFillBuffer(f.cb, r.buffer, r.offset, kBytes, 0xeeeeeeee);
            gpu::mirror_span_written(at, kBytes);
        });
        CHECK_EQ(m.drawn(p), int{v});
    }
    m.close();
}

NXTEST(results_of_a_dropped_submission) {
    const nvnapp::EachOnItsOwn each_on_its_own;
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    // compute_out_fault_eager sends small results back at once after two reads by the CPU: each case has ranges of its own, and they are read last
    struct Seen { uint8_t* p; int want; };
    std::vector<Seen> seen;
    uint8_t* p = m.base;
    const auto check = [&](int want) {
        CHECK_EQ(m.drawn(p), want);
        seen.push_back({p, want});
    };
    for (const How how : {How::Thrown, How::NotEnded}) {
        // one that they were to make
        std::memset(p += kBytes, 0x31, kBytes);
        m.submit(how, [&](Frame& f) { Memory::result(f, p, 0xee); });
        check(0x31);
        // an earlier one that they were to copy back
        std::memset(p += kBytes, 0x32, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x33); });
        m.submit(how, [&](Frame& f) { CHECK(gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther) != 0); });
        check(0x33);
        // an earlier one that they were to make anew
        std::memset(p += kBytes, 0x34, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x35); });
        m.submit(how, [&](Frame& f) { Memory::result(f, p, 0xee); });
        check(0x35);
        // copied back, then made anew
        std::memset(p += kBytes, 0x36, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x37); });
        m.submit(how, [&](Frame& f) {
            gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther);
            Memory::result(f, p, 0xee);
        });
        check(0x37);
        // made by a part that the GPU has already, then anew by the one that is dropped
        std::memset(p += kBytes, 0x38, kBytes);
        bool parts = false;
        m.submit(how, [&](Frame& f) {
            Memory::result(f, p, 0x39);
            parts = gpu::split_submission(f);
            Memory::result(f, p, 0xee);
        });
        check(parts ? 0x39 : 0x38);
        CHECK(parts);
        // made by such a part and copied back by the one that is dropped, which then makes it anew or not
        for (const bool anew : {false, true}) {
            std::memset(p += kBytes, 0x3a, kBytes);
            m.submit(how, [&](Frame& f) {
                Memory::result(f, p, 0x3b);
                parts = gpu::split_submission(f);
                CHECK(gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther) != 0);
                if (anew) Memory::result(f, p, 0xee);
            });
            check(parts ? 0x3b : 0x3a);
        }
    }
    for (const Seen& s : seen) CHECK_EQ(Memory::same(s.p), s.want);          // what the CPU reads
    m.close();
}
