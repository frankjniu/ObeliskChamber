// SPDX-License-Identifier: GPL-3.0-or-later
// The Ryujinx.Audio port ([audio] renderer = ryujinx) with our pieces: its command lists run by our DSP (port_bridge.h), and its
// sessions rendered on our audio thread ([audio] thread = native, port_thread.h) against its own two threads, plus the pacing rules
// that thread shares with our renderer's (audio_thread.h). The stream (tests/audio_native_stream.h) is game-shaped: voices in PCM16 and
// ADPCM, sub mixes, splitters, every effect kind, a 5.1 final mix down-mixed to a stereo device and a circular buffer sink. Our own
// renderer against the port's: test_audio_native_session.cpp.
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <memory>
#include <random>
#include <vector>

#include "../src/services/audio_native/port_bridge.h"
#include "../src/services/audio_native/port_thread.h"
#include "../src/services/audio_native/dsp_switch.h"
#include "audio_native_stream.h"
#include "test_framework.h"

NXTEST_GROUP(svc_audio_native_server)

namespace {
using namespace nxrt::audren;
using namespace audio_stream;
namespace an = nxrt::audio_native;
}  // namespace

// The port's server and generator with our DSP: its upsample, device sink and performance commands become our records (port_bridge.h).
NXTEST(native_dsp_runs_the_port_list_like_the_port_at_48_and_32_khz) {
    for (uint32_t rate : {48000u, 32000u})
    for (uint32_t perf_frames : {0u, 4u}) {
        std::vector<int16_t> out[2];
        std::vector<uint8_t> circular[2];
        for (int pass = 0; pass < 2; pass++) {
            fill_guest();
            PortSession s(perf_frames, rate);
            an::NativeDsp dsp;
            for (uint32_t f = 0; f < 120; f++) {
                if (!pass) {
                    REQUIRE(s.frame(f));
                    continue;
                }
                // The port's update and list, run by our DSP.
                std::vector<uint8_t> in = build_update(f);
                REQUIRE(s.renderer->Update(Span<uint8_t>(s.output.data(), s.output.size()), Span<uint8_t>(s.perf.data(), s.perf.size()),
                                           Span<const uint8_t>(in.data(), in.size())) == ResultCode::Success);
                std::unique_ptr<CommandList> list = AudioRenderSystemTestAccess::generate(*s.renderer);
                list->OutputDevice = s.device;
                list->StartTime = 0;
                dsp.run(*list, false);
            }
            out[pass] = s.device->out;
            circular[pass].assign(gArena + kCircular, gArena + kCircular + kCircularSize);
        }
        REQUIRE(out[0].size() == 120u * 240 * 2);
        CHECK(out[0] == out[1]);
        CHECK(circular[0] == circular[1]);
    }
}

namespace {

// A device whose samples outlive it (the processor destroys its devices when it stops).
std::mutex g_threadOutLock;
std::vector<int16_t> g_threadOut;

class KeptDevice : public Device {
  public:
    void AppendBuffer(Span<const int16_t> data, uint32_t) override {
        std::lock_guard<std::mutex> hold(g_threadOutLock);
        g_threadOut.insert(g_threadOut.end(), data.begin(), data.end());
    }
};

class KeptDriver : public IHardwareDeviceDriver {
  public:
    std::unique_ptr<IHardwareDevice> OpenHardwareDevice(uint32_t, uint32_t) override { return std::make_unique<KeptDevice>(); }
};

struct ThreadModeGuard {
    explicit ThreadModeGuard(an::ThreadMode m) { an::set_thread_mode_for_tests(m); }
    ~ThreadModeGuard() { an::set_thread_mode_for_tests(an::ThreadMode::Ryujinx); }
};

// One update, then the renderer runs on its own threads (the port's two, or our one) for a while; returns what the device got.
void run_threads(an::ThreadMode mode, std::vector<int16_t>& out, int64_t& ran_ms, bool& dsp_thread) {
    fill_guest();
    {
        std::lock_guard<std::mutex> hold(g_threadOutLock);
        g_threadOut.clear();
    }
    ThreadModeGuard guard(mode);
    NoEvent events[4];
    KeptDriver driver;
    AudioRendererManager manager;
    std::vector<IWritableEvent*> ev = {&events[0], &events[1], &events[2], &events[3]};
    manager.Initialize(ev, &driver);
    AudioRendererConfiguration c{};
    c.sample_rate = 48000, c.sample_count = 240, c.mix_buffer_count = kMixBuffers, c.sub_mix_buffer_count = kSubMixes;
    c.voice_count = kVoices, c.sink_count = kSinks, c.effect_count = kEffects;
    c.rendering_device = server::AudioRendererRenderingDevice::Dsp;
    c.execution_mode = server::AudioRendererExecutionMode::Auto;
    c.splitter_count = kSplitters, c.splitter_destination_count = kDestinations;
    c.revision = kRev;
    std::unique_ptr<AudioRenderSystem> renderer;
    REQUIRE(manager.OpenAudioRenderer(renderer, c, 0, at(kArena - 0x1000), AudioRendererManager::GetWorkBufferSize(c), 0x1234) ==
            ResultCode::Success);
    std::vector<uint8_t> output(0x20000), perf(0x10000);
    // One update only: a second one before any frame is rendered would mark effects as running that never ran (not a game sequence).
    for (uint32_t f = 0; f < 1; f++) {
        const std::vector<uint8_t> in = build_update(f);
        REQUIRE(renderer->Update(Span<uint8_t>(output.data(), output.size()), Span<uint8_t>(perf.data(), perf.size()),
                                 Span<const uint8_t>(in.data(), in.size())) == ResultCode::Success);
    }
    const auto start = std::chrono::steady_clock::now();
    renderer->Start();
    dsp_thread = an::ThreadAccess::has_dsp_thread(manager.Processor);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));  // about 50 frames at 5 ms
    renderer.reset();  // stops the session, then the threads
    ran_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::lock_guard<std::mutex> hold(g_threadOutLock);
    out = g_threadOut;
}

}  // namespace

// Our audio thread for the port ([audio] renderer = ryujinx, [audio] thread = native) gives the device the same samples, frame by frame, as the port's two threads.
NXTEST(native_audio_thread_renders_what_the_port_threads_render) {
    std::vector<int16_t> port, ours;
    int64_t port_ms = 0, ours_ms = 0;
    bool port_dsp = false, ours_dsp = true;
    run_threads(an::ThreadMode::Ryujinx, port, port_ms, port_dsp);
    run_threads(an::ThreadMode::Native, ours, ours_ms, ours_dsp);
    CHECK(port_dsp);   // the port renders on its DSP thread
    CHECK(!ours_dsp);  // ours starts none
    constexpr size_t kFrameSamples = 240 * 2;
    const size_t frames = std::min(port.size(), ours.size()) / kFrameSamples;
    CHECK_MSG(frames >= 10, "the threads rendered " + std::to_string(port.size() / kFrameSamples) + " and " +
                                std::to_string(ours.size() / kFrameSamples) + " frames");
    CHECK(port.size() % kFrameSamples == 0 && ours.size() % kFrameSamples == 0);
    CHECK(std::equal(port.begin(), port.begin() + static_cast<std::ptrdiff_t>(frames * kFrameSamples), ours.begin()));
    size_t loud = 0;
    for (size_t i = 0; i < frames * kFrameSamples; i++) loud += port[i] > 500 || port[i] < -500;
    CHECK_MSG(loud > frames * kFrameSamples / 8, "the threaded mix is mostly silent");
    // Both paced at most one frame per 5 ms (no device clock here), plus the few frames the schedule may run ahead.
    CHECK(static_cast<int64_t>(ours.size() / kFrameSamples) <= ours_ms / 5 + 6);
    CHECK(static_cast<int64_t>(port.size() / kFrameSamples) <= port_ms / 5 + 6);
}

// The pacer's two rules, on a fake clock.
NXTEST(native_audio_thread_pacing_follows_the_port_rules) {
    using an::Pacer;
    int64_t t = 1000000000;
    auto now = [&] { return t; };
    auto sleep = [&] { t += 1000000; };
    // With a device clock: wait while more than 40 ms is queued (the queue drains 1 ms per ms here), at most 8 frames (40 ms).
    {
        Pacer p(t);
        int64_t queued = 52000000;
        const int64_t start = t;
        p.wait([&] { return queued - (t - start); }, now, sleep);
        CHECK_EQ(t - start, 12000000);
        const int64_t start2 = t;
        p.wait([] { return int64_t{500000000}; }, now, sleep);  // a queue that never drains: give up after 8 frames
        CHECK_EQ(t - start2, 40000000);
        const int64_t start3 = t;
        p.wait([] { return int64_t{0}; }, now, sleep);  // under the target: no wait
        CHECK_EQ(t - start3, 0);
    }
    // Without one: one frame per 5 ms of host time.
    {
        Pacer p(t);
        const int64_t start = t;
        for (int i = 0; i < 10; i++) p.wait([] { return int64_t{-1}; }, now, sleep);
        CHECK_EQ(t - start, 50000000);
        // After a 100 ms stall the schedule doesn't render the 20 missed frames back to back: it drops to 3 frames behind, so two
        // frames go at once and then it is back to one per 5 ms (worked out by hand from the port's AudioProcessor::Wait).
        t += 100000000;
        std::vector<int64_t> waited;
        for (int i = 0; i < 6; i++) {
            const int64_t before = t;
            p.wait([] { return int64_t{-1}; }, now, sleep);
            waited.push_back((t - before) / 1000000);
        }
        CHECK(waited == (std::vector<int64_t>{0, 0, 5, 5, 5, 5}));
    }
}
