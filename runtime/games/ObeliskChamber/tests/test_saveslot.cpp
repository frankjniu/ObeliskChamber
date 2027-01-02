// SPDX-License-Identifier: GPL-3.0-or-later
// Save slots (ObeliskChamber_saveslot.cpp): automatic writes, manual confirmations and failed commits. Small folders made here; no game files.
#ifdef _WIN32
#include <windows.h>
#endif
#include <zstd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "ObeliskChamber_game.h"
#include "test_framework.h"
#include "test_platform.h"

NXTEST_GROUP(fefw_saveslot)

namespace stdfs = std::filesystem;
using namespace nxrt::games::ObeliskChamber;

namespace {

struct TempDir {
    stdfs::path p;
    explicit TempDir(const char* tag) {
        p = stdfs::temp_directory_path() / (std::string("nxrt_slot_") + tag + "_" + std::to_string(nxtest::process_id()));
        std::error_code ec;
        stdfs::remove_all(p, ec);
        stdfs::create_directories(p, ec);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(p, ec);
    }
};

void write_file(const stdfs::path& f, const std::string& text) {
    std::error_code ec;
    stdfs::create_directories(f.parent_path(), ec);
    std::ofstream(f, std::ios::binary | std::ios::trunc) << text;
}

std::string read_file(const stdfs::path& f) {
    std::ifstream in(f, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Small synthetic save container with the same two checksums and timestamp as the game.
std::string checkpoint(int second) {
    std::string data(0x124, 0);
    const std::string payload = "test checkpoint";
    auto word = [&](size_t at, uint32_t n) { std::memcpy(data.data() + at, &n, sizeof n); };
    auto checksum = [](const std::string& str) {
        uint32_t h = 2166136261u;
        for (unsigned char b : str) h = (h * 16777619u) ^ b;
        return h;
    };
    word(0, 0xcdefbcdd);
    word(4, 0xe0);
    word(0x58, 0x010107ea);  // Jan 1, 2026
    data[0x5e] = static_cast<char>(second);
    word(8, checksum(data.substr(0x20, 0xe0)));
    std::string packed(ZSTD_compressBound(payload.size()), 0);
    packed.resize(ZSTD_compress(packed.data(), packed.size(), payload.data(), payload.size(), 1));
    word(0x100, static_cast<uint32_t>(packed.size() + 32));
    word(0x104, 0xcdefbcdd);
    word(0x108, static_cast<uint32_t>(packed.size()));
    word(0x10c, checksum(payload));
    word(0x110, 3);
    return data + packed;
}

}  // namespace

NXTEST(continue_prefers_auto_then_newest_intact_manual) {
    TempDir t("recover");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    write_file(t.p / "002" / "Auto", checkpoint(20));
    write_file(t.p / "000" / "Auto", checkpoint(10));
    write_file(t.p / "003" / "Auto", checkpoint(30).substr(0, 0x124));
    write_file(t.p / "004" / "Auto", checkpoint(40));
    write_file(t.p / "004" / "Auto.bak", checkpoint(50));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("004"));
    auto bad_header = checkpoint(40);
    bad_header[0x58] ^= 1;
    write_file(t.p / "004" / "Auto", bad_header);
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("002"));
    write_file(t.p / "Auto" / "Auto", checkpoint(1));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto"));
    auto damaged = checkpoint(1);
    damaged.back() ^= 1;
    write_file(t.p / "Auto" / "Auto", damaged);
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("002"));
    CHECK_EQ(read_file(t.p / "Auto" / "Auto"), damaged);
}

NXTEST(manual_order_uses_save_time_and_does_not_change_continue) {
    TempDir t("order");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    write_file(t.p / "Auto003" / "Auto", checkpoint(1));
    write_file(t.p / "000" / "Auto", "truncated");
    write_file(t.p / "001" / "Auto", checkpoint(2));
    write_file(t.p / "005" / "Auto", checkpoint(30));
    write_file(t.p / "004" / "Auto", checkpoint(30));
    write_file(t.p / "001" / "note.txt", "edited later");
    CHECK_EQ(saveslot_order_for_tests(root, true), std::string("004,005,001,000"));
    CHECK_EQ(saveslot_order_for_tests(root, false), std::string("000,001,004,005"));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto003"));
    CHECK_EQ(read_file(t.p / "000" / "Auto"), std::string("truncated"));
}

NXTEST(new_game_rotates_only_on_successful_checkpoint) {
    TempDir t("newgame");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    write_file(t.p / "Auto" / "Auto", checkpoint(1));
    write_file(t.p / "001" / "Auto", checkpoint(2));
    write_file(t.p / "new-game" / "Auto", checkpoint(3));
    CHECK(saveslot_save_to_for_tests(root, "new-game", "Auto", false).empty());
    CHECK_EQ(read_file(t.p / "Auto" / "Auto"), checkpoint(1));
    CHECK_EQ(saveslot_save_to_for_tests(root, "new-game", "Auto"), std::string("Auto001"));
    CHECK_EQ(read_file(t.p / "Auto000" / "Auto"), checkpoint(1));
    CHECK_EQ(read_file(t.p / "Auto001" / "Auto"), checkpoint(3));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto001"));
    CHECK_EQ(read_file(t.p / "001" / "Auto"), checkpoint(2));
}

// The New Slot row is the lowest free folder. When the save cannot move there, that folder still looks free: the save goes to the next
// free one, and the slot in use (which the player chose to keep) is not saved over (outside review, Dec 2026).
NXTEST(save_to_new_slot_that_fails_goes_to_the_next_free_slot) {
    NXTEST_WINDOWS_ONLY("an open file can be deleted on Linux");
#ifdef _WIN32
    TempDir t("newslot");
    write_file(t.p / "000" / "Auto", "slot 000");
    stdfs::create_directories(t.p / "001");                    // free (no Auto), the New Slot row
    // 001 cannot be set aside: its .bak folder holds a file another program keeps open without sharing, so it can't be cleared
    write_file(t.p / "001.bak" / "held", "x");
    HANDLE h = CreateFileW((t.p / "001.bak" / "held").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    const std::u8string root = t.p.u8string();
    const std::string landed = saveslot_save_to_for_tests(std::string(root.begin(), root.end()), "000", "001");
    CloseHandle(h);
    CHECK_EQ(landed, std::string("002"));
    CHECK_EQ(read_file(t.p / "002" / "Auto"), std::string("slot 000"));   // a copy of the save, which the game's write then updates
    CHECK(!stdfs::exists(t.p / "001" / "Auto"));
#endif
}

// A slot picked that takes the save: the save goes there.
NXTEST(save_to_picked_slot) {
    TempDir t("picked");
    write_file(t.p / "000" / "Auto", "slot 000");
    write_file(t.p / "001" / "Auto", "slot 001");
    const std::u8string root = t.p.u8string();
    CHECK_EQ(saveslot_save_to_for_tests(std::string(root.begin(), root.end()), "000", "001"), std::string("001"));
    CHECK_EQ(read_file(t.p / "001" / "Auto"), std::string("slot 000"));
    CHECK_EQ(read_file(t.p / "001.bak" / "Auto"), std::string("slot 001"));   // the slot saved over keeps its old save beside it
}

NXTEST(automatic_writes_rotate_without_modifying_the_source) {
    TempDir t("fork");
    write_file(t.p / "000" / "Auto", checkpoint(1));
    write_file(t.p / "000" / "Global", "campaign");
    write_file(t.p / "000" / "Chapter_Kai_1_3", "chapter");
    write_file(t.p / "000" / "note.txt", "keep");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    CHECK_EQ(saveslot_save_to_for_tests(root, "000", "Auto", true, 2), std::string("Auto000"));
    CHECK_EQ(read_file(t.p / "Auto000" / "Global"), std::string("campaign"));
    CHECK_EQ(read_file(t.p / "Auto000" / "Chapter_Kai_1_3"), std::string("chapter"));
    CHECK(!stdfs::exists(t.p / "Auto000" / "note.txt"));
    write_file(t.p / "001" / "Auto", checkpoint(2));
    CHECK_EQ(saveslot_save_to_for_tests(root, "001", "Auto", true, 2), std::string("Auto001"));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto001"));
    CHECK(saveslot_save_to_for_tests(root, "001", "Auto", false, 2).empty());
    CHECK_EQ(read_file(t.p / "Auto000" / "Auto"), checkpoint(1));
    // Load the oldest file, then wrap onto that very slot.
    CHECK_EQ(saveslot_save_to_for_tests(root, "Auto000", "Auto", true, 2), std::string("Auto000"));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto000"));
    CHECK_EQ(read_file(t.p / "Auto001" / "Auto"), checkpoint(2));
    CHECK(!stdfs::exists(t.p / "Auto000.bak"));
    CHECK(!stdfs::exists(t.p / "Auto002"));
    CHECK_EQ(read_file(t.p / "000" / "Auto"), checkpoint(1));
    CHECK_EQ(read_file(t.p / "000" / "note.txt"), std::string("keep"));
    write_file(t.p / "Auto000" / "Auto", "damaged");
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto001"));
}

NXTEST(default_rotation_wraps_after_fifty_and_shrink_archives_excess) {
    TempDir t("limit");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    write_file(t.p / "000" / "Auto", checkpoint(1));
    for (int i = 0; i <= 50; ++i) {
        char expected[16];
        std::snprintf(expected, sizeof expected, "Auto%03d", i % 50);
        CHECK_EQ(saveslot_save_to_for_tests(root, "000", "Auto"), std::string(expected));
    }
    CHECK(!stdfs::exists(t.p / "Auto050"));
    CHECK_EQ(saveslot_preferred_for_tests(root), std::string("Auto000"));
    CHECK_EQ(saveslot_save_to_for_tests(root, "000", "Auto", true, 1), std::string("Auto001"));
    CHECK_EQ(read_file(t.p / "autosave-archive" / "Auto000" / "Auto"), checkpoint(1));
    CHECK(!stdfs::exists(t.p / "Auto000"));
    CHECK_EQ(saveslot_save_to_for_tests(root, "Auto001", "Auto", true, 1), std::string("Auto001"));
}

NXTEST(damaged_checkpoint_never_replaces_history) {
    TempDir t("damaged");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    write_file(t.p / "Auto000" / "Auto", checkpoint(1));
    write_file(t.p / "new-game" / "Auto", "truncated");
    CHECK(saveslot_save_to_for_tests(root, "new-game", "Auto", true, 1).empty());
    CHECK_EQ(read_file(t.p / "Auto000" / "Auto"), checkpoint(1));
}

NXTEST(manual_save_from_auto_and_overwrite_same_slot) {
    TempDir t("same");
    write_file(t.p / "Auto" / "Auto", "checkpoint");
    const auto u = t.p.u8string();
    const std::string root(u.begin(), u.end());
    CHECK_EQ(saveslot_save_to_for_tests(root, "Auto", "000"), std::string("000"));
    write_file(t.p / "000" / "note.txt", "named");
    CHECK_EQ(saveslot_save_to_for_tests(root, "000", "000"), std::string("000"));
    CHECK_EQ(read_file(t.p / "000" / "note.txt"), std::string("named"));
    CHECK_EQ(read_file(t.p / "000.bak" / "Auto"), std::string("checkpoint"));
    CHECK_EQ(read_file(t.p / "Auto" / "Auto"), std::string("checkpoint"));
}

NXTEST(failed_auto_fork_never_falls_back_to_numbered_save) {
    TempDir t("locked");
    write_file(t.p / "003" / "Auto", checkpoint(1));
    write_file(t.p / "Auto000" / "Auto", "old");
    write_file(t.p / "Auto000.bak" / "held", "x");
    HANDLE h = CreateFileW((t.p / "Auto000.bak" / "held").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    const auto u = t.p.u8string();
    const auto result = saveslot_save_to_for_tests(std::string(u.begin(), u.end()), "003", "Auto", true, 1);
    CloseHandle(h);
    CHECK(result.empty());
    CHECK_EQ(read_file(t.p / "003" / "Auto"), std::string(checkpoint(1)));
    CHECK_EQ(read_file(t.p / "Auto000" / "Auto"), std::string("old"));
}

NXTEST(failed_commit_leaves_manual_and_auto_intact) {
    TempDir t("commit");
    write_file(t.p / "Auto" / "Auto", "automatic");
    write_file(t.p / "000" / "Auto", "manual");
    const auto u = t.p.u8string();
    CHECK(saveslot_save_to_for_tests(std::string(u.begin(), u.end()), "Auto", "000", false).empty());
    CHECK_EQ(read_file(t.p / "000" / "Auto"), std::string("manual"));
    CHECK_EQ(read_file(t.p / "Auto" / "Auto"), std::string("automatic"));
    CHECK(!stdfs::exists(t.p / "000.bak"));
}
