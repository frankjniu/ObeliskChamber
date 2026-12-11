// SPDX-License-Identifier: GPL-3.0-or-later
// Experimental features: off-by-default switches offered to players in the launcher's Settings > Experimental tab and the F1 menu's
// Experimental tab. The list is docs/experimental.json (cmake/experimental.cmake turns it into the table behind experimental_features() and
// checks it against the settings docs, docs/config/*.md, where each such key has Kind "Experimental"). src/diag/experimental.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt {

struct ExperimentalFeature {
    const char* section;
    const char* key;
    const char* on;          // the value written when a player turns it on
    const char* def;         // the value in force when the key is missing
    const char* compare;     // "bool", "number" or "text": how a value compares with def
    const char* group;       // "speed", "picture", "amd_intel"
    unsigned vendors;        // GPU vendors it was meant for: 1 NVIDIA, 2 AMD, 4 Intel; 0 = every GPU
    bool restart;            // read once, at start
    bool launcher_only;      // the game cannot change it (a Set up key): the F1 tab shows it without a box
    bool setup;              // Set up must run again after a change
    const char* owner;
    const char* review_by;   // the release by which it becomes a default or is removed
    const char* title;
    const char* help;
    const char* tested;
};

constexpr unsigned kExpNvidia = 1, kExpAmd = 2, kExpIntel = 4;

const ExperimentalFeature* experimental_features(size_t* count);
// True when `value` means something other than the feature's default (booleans and numbers by meaning, text case-insensitively).
bool experimental_value_on(const ExperimentalFeature& f, const std::string& value);
// The feature as the ini (or an environment variable) sets it now.
bool experimental_on(const ExperimentalFeature& f);
// "[nvn] split_submit_ms = 2, [gfx] rt_no_storage = true", the features on now; empty when none.
std::string experimental_on_text();
// The vendor bit of a PCI vendor id (0x10de, 0x1002 / 0x1022, 0x8086), 0 for others.
unsigned experimental_vendor_bit(uint32_t pci_vendor);

// At start (core/runtime.cpp): logs the features that are on and adds them to the freeze dump.
void experimental_start();
// Once the GPU is picked (gfx/vk_device.cpp): <exe>_gpu.json next to the exe, {"vendor": "nvidia", "name": "..."} for the launcher's
// vendor notes on its Experimental tab ([fs] gpu_status = false: not written).
void experimental_gpu(uint32_t pci_vendor, const std::string& name);
// The vendor bit of the GPU experimental_gpu() was given (0 before that, or for another vendor): the F1 tab's vendor notes.
unsigned experimental_gpu_vendor();
// The crash report's line (diag/crash.cpp): "experimental features on: ...\n" as experimental_start() found them (what this run uses;
// F1 changes apply at the next start), or empty when none. Reads a fixed string: no config lookups or locks in the crash path.
std::string experimental_report_text();

}  // namespace nxrt
