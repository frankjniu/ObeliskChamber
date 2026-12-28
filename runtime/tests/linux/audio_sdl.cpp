// SPDX-License-Identifier: GPL-3.0-or-later
// Linux SDL sink in the host audio group. No speakers or sound server needed.
#include <SDL3/SDL.h>

#include "nxrt/audio_post.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "test_framework.h"

NXTEST_GROUP(svc_xaudio2)

NXTEST(sdl_reconnects_and_direct_opens_observe_the_backend_delay) {
    using namespace nxrt;
    struct Reset {
        ~Reset() {
            SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
            config_clear();
        }
    } reset;
    REQUIRE(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    auto sink = audio::make_sdl_sink();
    REQUIRE(sink && sink->open(48000, 2));
    REQUIRE(sink->device_playing());

    // A new choice must release the old connection. No backend is available this time.
    REQUIRE(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "nxrt_missing_driver", SDL_HINT_OVERRIDE));
    config_set("audio", "device", "another device");
    SDL_Delay(1050);
    int16_t pcm[2] = {};
    CHECK_EQ(sink->write(pcm, 1), 0u);
    CHECK(!sink->device_playing());
    CHECK(audio::output_status().empty());

    // The host retries open() directly, even before write() has another chance to check the device.
    REQUIRE(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    SDL_Delay(1050);
    CHECK(!sink->open(48000, 2));
    SDL_Delay(4050);
    REQUIRE(sink->open(48000, 2));
    CHECK_EQ(sink->write(pcm, 1), 1u);
    CHECK(sink->device_playing());
    CHECK(!audio::output_status().empty());
}
