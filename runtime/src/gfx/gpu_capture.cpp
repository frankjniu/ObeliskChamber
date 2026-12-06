// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] renderdoc: one-frame GPU captures through RenderDoc's in-application API (declarations in include/nxrt/gpu_capture.h).
// RenderDoc (https://renderdoc.org, Baldur Karlsson, MIT) is not linked or shipped: third_party/renderdoc/renderdoc_app.h only declares
// its API, and renderdoc.dll comes from the developer's own install at run time. The DLL must be in the process before the Vulkan loader
// creates the instance: loading it sets ENABLE_VULKAN_RENDERDOC_CAPTURE, which turns on RenderDoc's implicit Vulkan layer. A layer only
// offers the extensions it supports, so a capture run may take other paths than play where an extension goes missing (the log's device
// lines show which); DLSS and frame generation go through Streamline and NGX, which RenderDoc may not capture: use another upscaler then.
#include "nxrt/gpu_capture.h"

#include <cctype>
#include <filesystem>
#include <mutex>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "../../third_party/renderdoc/renderdoc_app.h"

namespace nxrt::gpu_capture {
namespace {

constexpr const char* kTag = "gpu_capture";

struct State {
    std::once_flag once;
    std::mutex mu;                        // the path template and the trigger go together
    RENDERDOC_API_1_6_0* api = nullptr;
    std::string dir;                      // absolute, UTF-8
    uint32_t frames = 1;
    uint32_t expected = 0;                // RenderDoc's capture count once the last requested capture is written
};

std::filesystem::path from_u8(const std::string& s) { return std::filesystem::u8path(s); }   // as services/fs_volume.cpp
std::string to_u8(const std::filesystem::path& p) {
    const auto u = p.u8string();   // std::u8string in C++20
    return std::string(u.begin(), u.end());
}

State& S() {
    static State s;
    return s;
}

bool switch_on() {
    std::string v = config_get_str("gfx", "renderdoc", "off");
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v == "on" || v == "true" || v == "1";
}

#ifdef _WIN32
// renderdoc.dll: already in the process (started from RenderDoc's UI), [gfx] renderdoc_dll, the DLL search path, then the default install.
HMODULE find_renderdoc(std::string* from) {
    if (HMODULE m = GetModuleHandleW(L"renderdoc.dll")) { *from = "already loaded"; return m; }
    const std::string want = config_get_str("gfx", "renderdoc_dll", "");
    if (!want.empty()) {
        HMODULE m = LoadLibraryW(from_u8(want).wstring().c_str());
        if (m) *from = want;
        else NXLOG_W(kTag, "[gfx] renderdoc_dll '%s' could not be loaded (error %lu)", want.c_str(), GetLastError());
        return m;
    }
    if (HMODULE m = LoadLibraryW(L"renderdoc.dll")) { *from = "the DLL search path"; return m; }
    wchar_t pf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::filesystem::path p = std::filesystem::path(pf) / L"RenderDoc" / L"renderdoc.dll";
        if (HMODULE m = LoadLibraryW(p.wstring().c_str())) { *from = to_u8(p); return m; }
    }
    return nullptr;
}
#endif

void init_once() {
    State& s = S();
    if (!switch_on()) return;
#ifdef _WIN32
    std::string from;
    HMODULE m = find_renderdoc(&from);
    if (!m) {
        NXLOG_W(kTag, "[gfx] renderdoc is on but renderdoc.dll was not found (install RenderDoc, or set [gfx] renderdoc_dll): no captures");
        return;
    }
    auto get_api = reinterpret_cast<pRENDERDOC_GetAPI>(reinterpret_cast<void*>(GetProcAddress(m, "RENDERDOC_GetAPI")));
    void* p = nullptr;
    if (!get_api || get_api(eRENDERDOC_API_Version_1_6_0, &p) != 1 || !p) {
        NXLOG_W(kTag, "renderdoc.dll (%s) does not offer API 1.6 (RenderDoc 1.21 or newer is needed): no captures", from.c_str());
        return;
    }
    s.api = static_cast<RENDERDOC_API_1_6_0*>(p);
    int major = 0, minor = 0, patch = 0;
    s.api->GetAPIVersion(&major, &minor, &patch);

    std::string dir = config_get_str("gfx", "renderdoc_dir", "");
    std::error_code ec;
    std::filesystem::path dp = dir.empty() ? std::filesystem::current_path(ec) / "captures" : from_u8(dir);
    dp = std::filesystem::absolute(dp, ec);
    std::filesystem::create_directories(dp, ec);
    s.dir = to_u8(dp);
    const int64_t frames = config_get_int("gfx", "renderdoc_frames", 1);
    s.frames = static_cast<uint32_t>(frames < 1 ? 1 : frames > 10 ? 10 : frames);

    s.api->SetCaptureKeys(nullptr, 0);                       // RenderDoc's own F12 / Print Screen: off, [gfx] renderdoc_key replaces them
    s.api->SetFocusToggleKeys(nullptr, 0);
    s.api->MaskOverlayBits(eRENDERDOC_Overlay_None, eRENDERDOC_Overlay_None);   // no overlay in the picture (screenshots, shot_diff)
    s.api->SetCaptureOptionU32(eRENDERDOC_Option_CaptureCallstacks, 0);
    s.api->SetCaptureFilePathTemplate(to_u8(from_u8(s.dir) / "capture").c_str());
    NXLOG_I(kTag, "RenderDoc loaded, API %d.%d.%d (%s): captures of %u frame(s) go to %s", major, minor, patch, from.c_str(), s.frames,
            s.dir.c_str());
#else
    NXLOG_W(kTag, "[gfx] renderdoc is only supported on Windows");
#endif
}

}  // namespace

void preinit() { std::call_once(S().once, init_once); }

bool active() { return S().api != nullptr; }

uint32_t frames() { return S().frames; }

void layer_check(bool present) {
    State& s = S();
    if (!s.api || present) return;
    NXLOG_W(kTag, "RenderDoc loaded but its Vulkan layer (VK_LAYER_RENDERDOC_Capture) is not registered (a portable copy?): "
                  "install RenderDoc, or start the game from RenderDoc's UI; no captures");
    s.api = nullptr;
}

bool trigger(const std::string& name, std::string* why_not) {
    State& s = S();
    if (!s.api) {
        if (why_not) *why_not = switch_on() ? "RenderDoc did not load (see the gpu_capture log lines)" : "[gfx] renderdoc is off";
        return false;
    }
    std::string base = name.empty() ? std::string("capture") : name;
    for (char& c : base)
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
    std::lock_guard<std::mutex> lk(s.mu);
    // RenderDoc reads the path template when it writes a capture (on the presenting thread): never change it while one is pending
    if (s.api->GetNumCaptures() < s.expected) {
        if (why_not) *why_not = "the last capture is still being taken";
        return false;
    }
    s.expected = s.api->GetNumCaptures() + s.frames;
    s.api->SetCaptureFilePathTemplate(to_u8(from_u8(s.dir) / base).c_str());
    if (s.frames > 1) s.api->TriggerMultiFrameCapture(s.frames);
    else s.api->TriggerCapture();
    NXLOG_I(kTag, "capture requested: %u frame(s) to %s\\%s_frame<N>.rdc", s.frames, s.dir.c_str(), base.c_str());
    return true;
}

uint32_t captures_written() { return S().api ? S().api->GetNumCaptures() : 0; }

std::string last_capture_path() {
    State& s = S();
    if (!s.api) return {};
    const uint32_t n = s.api->GetNumCaptures();
    if (n == 0) return {};
    uint32_t len = 0;
    if (!s.api->GetCapture(n - 1, nullptr, &len, nullptr) || len == 0) return {};
    std::string path(len, '\0');
    if (!s.api->GetCapture(n - 1, path.data(), &len, nullptr)) return {};
    while (!path.empty() && path.back() == '\0') path.pop_back();
    return path;
}

}  // namespace nxrt::gpu_capture
