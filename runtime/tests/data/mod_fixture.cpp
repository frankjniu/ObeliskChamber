// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic code mod for the startup tests. Stop the child inside the selected call, before the loader can record its result.
#include <windows.h>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include "nxrt/mod_api.h"

namespace {
bool second;
char mode[32];

void stop_at(const char* step) {
    if (second && std::strcmp(mode, step) == 0) TerminateProcess(GetCurrentProcess(), 42);
}
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        wchar_t path[1024]{};
        GetModuleFileNameW(instance, path, 1024);
        second = std::wcsstr(path, L"\\Blue\\exefs\\") != nullptr;
        GetEnvironmentVariableA("MOD_FIXTURE", mode, sizeof mode);
        stop_at("load");
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int nxmod_early(const NxModApi* api, const char*) {
    stop_at("early");
    if (!std::strncmp(mode, "decline", 7)) {
        api->edit_file("Data/table", [](const NxModFile* file, void*) {
            if (!second) file->replace(file, "A", 1);
            else if (std::strcmp(mode, "decline_noop")) file->replace(file, "B", 1);
        }, nullptr);
        if (second && !std::strcmp(mode, "decline_early")) return 1;
    }
    return 0;
}

extern "C" __declspec(dllexport) int nxmod_init(const NxModApi* api, const char*) {
    stop_at("init");
    if (second && !std::strcmp(mode, "busy")) {
        wchar_t exe[1024]{};
        GetModuleFileNameW(nullptr, exe, 1024);
        const auto path = std::filesystem::path(exe).replace_extension().wstring() + L"_mods.json";
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) TerminateProcess(GetCurrentProcess(), 43);
        HANDLE thread = CreateThread(nullptr, 0, [](void* handle) -> DWORD {
            Sleep(5);
            CloseHandle(handle);
            return 0;
        }, file, 0, nullptr);
        if (!thread) TerminateProcess(GetCurrentProcess(), 44);
        CloseHandle(thread);
    }
    if (second && !std::strncmp(mode, "decline", 7)) {
        api->notice(api, 1, "withdraw this");
        return 2;
    }
    return 0;
}
