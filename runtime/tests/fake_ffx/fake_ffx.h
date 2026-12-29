// SPDX-License-Identifier: GPL-3.0-or-later
// What the stand-in for AMD's library tells the test (fake_ffx.cpp).
#pragma once
#include <cstdint>

struct FakeFfxState {
    uint64_t presents = 0, generated = 0;   // presents of the game's frames; those of them with generation on
    uint64_t unprepared = 0;                // generation on at a present whose frame had no prepare dispatch
    uint64_t contexts = 0, refused = 0;     // frame generation contexts made, and those that were not
    bool on = false, hudless = false;       // as last configured
    uint64_t frame = 0, prepared = 0;       // the frame last configured, and last prepared
};
using PfnFakeFfxState = const FakeFfxState* (*)();   // "fake_ffx_state"
using PfnFakeFfxRefuse = void (*)(bool);             // "fake_ffx_refuse": no frame generation context is made from now on, or again
