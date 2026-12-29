// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the DLL loader in fresh processes, including interrupted starts with a previous run's status still on disk.
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <process.h>
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/hooks.h"
#include "nxrt/mod_notice.h"
#include "nxrt/services_api.h"
#include "test_framework.h"

NXTEST_GROUP(mod_start)

namespace fs = std::filesystem;
namespace {
fs::path exe() {
    wchar_t path[1024]{};
    GetModuleFileNameW(nullptr, path, 1024);
    return path;
}

std::string status() {
    std::ifstream f(exe().replace_extension().wstring() + L"_mods.json");
    return std::string(std::istreambuf_iterator<char>(f), {});
}

struct Mods {
    fs::path dir = "test_mods_" + std::to_string(GetCurrentProcessId());
    Mods() {
        for (const auto* mod : {"Amber", "Blue"}) {
            const auto folder = dir / mod / "exefs";
            fs::create_directories(folder);
            fs::copy_file(exe().parent_path() / "mod_fixture.dll", folder / "same.dll", fs::copy_options::overwrite_existing);
        }
    }
    ~Mods() {
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::remove(exe().replace_extension().wstring() + L"_mods.json", ec);
    }
    intptr_t run(const wchar_t* mode) {
        return _wspawnl(_P_WAIT, exe().c_str(), L"nxrt_tests", L"--child", L"mods", dir.c_str(), mode, nullptr);
    }
};
}

NXTEST_CHILD(mods) {
    if (argc != 2) return 1;
    const std::string mode = argv[1];
    _putenv_s("NXRT_FS_MODS", mode == "empty" ? "test_no_code_mods" : argv[0]);
    _putenv_s("MOD_FIXTURE", argv[1]);
    _putenv_s("NXRT_MOD_RUN", mode == "long" ? std::string(97, 'x').c_str() : argv[1]);
    _putenv_s("NXRT_FS_MOD_STATUS", mode == "off" ? "0" : "1");
    nxrt::services::modapi::load_dll_mods(0, 0x1000, nullptr);
    const bool declined = mode.starts_with("decline");
    const bool edited = mode == "decline_edit";
    std::vector<uint8_t> data{'X'};
    if (declined && !nxrt::services::modapi::file_edit_run("/Data/table", data)) return 10;
    Ctx c{};
    nx_hook_entry(&c, 0x1000);
    if (declined) {
        if (data.size() != 1 || data.front() != (edited ? 'B' : 'A')) return 11;
        const auto entries = nxrt::modnotice::entries_for_tests();
        if (entries.size() != size_t(edited)) return 12;
        if (edited && (entries[0].owner != nxrt::modnotice::kHostOwner || entries[0].text.find("Blue/same.dll") == std::string::npos ||
                       entries[0].text.find("restart") == std::string::npos)) return 13;
    }
    if (nxrt::config_log_unread(1) != 0) return 2;
    for (const auto& e : nxrt::config_given()) if (e.key == "NXRT_MOD_RUN") return 5;
    EXCEPTION_RECORD rec{};
    CONTEXT context{};
    EXCEPTION_POINTERS ep{&rec, &context};
    const auto report = nxrt::crash_build_report(&ep);
    if (mode == "off" || mode == "empty") return report.find("Mod run: ") == std::string::npos ? 0 : 3;
    if (mode == "bad!" || mode == "long") return report.find("Mod run: ") != std::string::npos ? 0 : 6;
    return report.find(std::string("Mod run: ") + argv[1] + "\n") != std::string::npos ? 0 : 4;
}

NXTEST(interrupted_calls_have_a_current_owner) {
    Mods mods;
    CHECK_EQ(mods.run(L"previous"), 0);
    for (const auto* step : {L"load", L"early", L"init"}) {
        REQUIRE(mods.run(step) == 42);
        const auto text = status();
        const auto name = fs::path(step).string();
        CHECK(text.find("\"run\": \"" + name + "\"") != std::string::npos);
        CHECK(text.find("\"active\": {\"mod\": \"Blue\", \"dll\": \"same.dll\", \"step\": \"" + name + "\"}") != std::string::npos);
        if (name == "init") CHECK(text.find("\"state\": \"started\"") != std::string::npos);
    }
    CHECK_EQ(mods.run(L"retry_1-2"), 0);
    const auto text = status();
    CHECK(text.find("\"active\"") == std::string::npos);
    CHECK(text.find("\"run\": \"retry_1-2\"") != std::string::npos);
    CHECK(text.find("\"phase\": \"started\"") != std::string::npos);
    CHECK_EQ(mods.run(L"off"), 0);
    CHECK(status() == text);
    HANDLE h = CreateFileW((exe().replace_extension().wstring() + L"_mods.json").c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    CHECK_EQ(mods.run(L"locked"), 0);
    CloseHandle(h);
    CHECK(status() == text);
    CHECK_EQ(mods.run(L"bad!"), 0);
    CHECK(status().find("bad!") == std::string::npos);
    CHECK_EQ(mods.run(L"long"), 0);
    CHECK(status().find(std::string(97, 'x')) == std::string::npos);
    CHECK_EQ(mods.run(L"empty"), 0);
    CHECK(status().empty());
}

NXTEST(status_reader_during_init_does_not_leave_an_active_call) {
    Mods mods;
    CHECK_EQ(mods.run(L"busy"), 0);
    const auto text = status();
    CHECK(text.find("\"run\": \"busy\"") != std::string::npos);
    CHECK(text.find("\"active\"") == std::string::npos);
    CHECK(text.find("\"phase\": \"started\"") != std::string::npos);
}

NXTEST(only_a_declining_editor_that_replaced_data_leaves_a_warning) {
    Mods mods;
    for (const auto* mode : {L"decline_early", L"decline_noop", L"decline_edit"}) {
        CHECK_EQ(mods.run(mode), 0);
        const auto text = status();
        const auto warning = text.find("\"edits_remain\": true");
        CHECK((warning != std::string::npos) == (std::wstring(mode) == L"decline_edit"));
        if (warning != std::string::npos) CHECK(warning > text.find("\"mod\": \"Blue\""));
    }
}
