// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: save slots ([fefw] save_slots, default on; the slot in use is [fefw] save_slot).
//
// Reads follow the selected file. Automatic writes use a working copy until a complete checkpoint commits. Only the Save dialog's Yes
// starts a manual save, published from a staging folder after commit. Browsing and loading leave all files untouched.
//
// The slot is chosen in the game's own entries (main of update 131072, 1.2.0's in ObeliskChamber_build.h; names after the community decompilation's, addresses 131072's):
//   title: Continue      vtable 0x20c2d78, ACall 0x16d4ae0                                    opens the Load list
//   title: New Game      vtable 0x20c2b08, ACall 0x16d4810                                    starts fresh, autosaves to Auto
//                        The title menu's builder (0x16d2d60) makes New Game selectable only without a save (item+0x51 = !exists,
//                        read through slot 6 alone) and Continue only with one. With slots a new game overwrites nothing, so
//                        New Game's slot 6 answers yes always. The menu's cursor then starts on New Game (the first selectable entry),
//                        so the first time a title menu draws Continue, the cursor is put on Continue ([fefw] title_continue).
//   title: Delete Save   vtable 0x20c41e8, ACall 0x16d6910 (Extra)                            file list, then both native prompts
//   + menu: Save         vtables 0x212ab80, 0x20144e8 (hub), 0x214c8c0; ACall 0x188b880 (the save prompt, 0x16da940(root))
//                        A opens a list (ObeliskChamber_optmenu.cpp's pick list) with a Save tab (New Save File, then the numbered files: A on a row
//                        brings the game's own save prompt, and the save goes to that row's slot) and a Load tab (the slots: A on
//                        a row brings the game's own Continue prompt for that slot's save, and Yes loads it)
// The title's menus are single-column: left / right reach the current item's slots 39 / 40 (BasicMenuItem: (item, wrap) -> changed), and
// slot 55 redraws its text from slot 2 (GetText). The + menu is a grid (left / right move its cursor), hence the list there.
//
// Each row uses the game's Common_DialogSave panel. Auto can only be selected for loading.
// Notes (#277): Y on a row with a save opens the on-screen keyboard (services_api.h swkbdui, the one the game's own keyboard requests use)
// for a name or note of that slot, kept as "note.txt" in the slot's folder (the game ignores it; a save to another slot starts that slot without a note). The
// row's label and help line show it. [fefw] save_notes = false: no notes.
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <initializer_list>
#include <mutex>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"

#include <zstd.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/services.h"
#include "nxrt/services_api.h"

namespace nxrt::games::ObeliskChamber {
bool save_idle();   // below: no save or load of the game is running
namespace {
namespace stdfs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr const char* kTag = "fefw.saveslot";
const auto& kVtContinue = g_build.saveslot.kVtContinue;
const auto& kVtNewGame = g_build.saveslot.kVtNewGame;
const auto& kVtDelete = g_build.saveslot.kVtDelete;
const auto& kVtContinueNew = g_build.saveslot.kVtContinueNew;
const auto& kVtSave = g_build.saveslot.kVtSave;
const auto& kGetText = g_build.saveslot.kGetText;
const auto& kContinueA = g_build.saveslot.kContinueA;
const auto& kNewGameA = g_build.saveslot.kNewGameA;
const auto& kDeleteA = g_build.saveslot.kDeleteA;
const auto& kSaveA = g_build.saveslot.kSaveA;
const auto& kContinueNewA = g_build.saveslot.kContinueNewA;
const auto& kBaseNext = g_build.saveslot.kBaseNext;
const auto& kBasePrev = g_build.saveslot.kBasePrev;
const auto& kBaseDecidable = g_build.saveslot.kBaseDecidable;
constexpr int kSlotText = 2, kSlotDecidable = 6, kSlotACall = 25, kSlotNext = 39, kSlotPrev = 40, kSlotRedraw = 55;
constexpr uint32_t kOpened = 9;                       // what an entry answers when it opened a screen
constexpr auto kPrompt = std::chrono::minutes(30);    // and, once it was, for the save behind the game's prompt
enum Kind { kNone, kContinue, kNewGame, kDelete, kSave };
enum Pending { kPendNone, kPendSave, kConfirmed, kWriting };
constexpr const char* kAuto = "Auto";
constexpr const char* kNew = "new-game";
constexpr const char* kManual = "manual.tmp";
constexpr const char* kWorking = "auto.tmp";
constexpr int kMaxAutosaves = 1000;
constexpr int kDefaultAutosaves = 50;
int g_autosave_count = kDefaultAutosaves;
bool g_staged = false;  // uncommitted automatic writes in auto.tmp

uint64_t g_base = 0;
bool g_on = true, g_hooked = false, g_failed = false;
bool g_tc_ok = false;   // [fefw] title_continue: SetCurrent is where it was expected
bool g_global_ok = false;        // [fefw] reread_global, and the game's Global read is where it was expected
std::atomic<bool> g_global_stale{false};   // the slot in use changed to another playthrough: Global is read again (global_frame)
bool g_notes = true;             // [fefw] save_notes
std::atomic<bool> g_note_open{false};   // a note's keyboard question is open (one at a time)
constexpr size_t kNoteMax = 40;  // characters

std::mutex g_mu;                 // everything below: the game's threads (the path hook) and its main thread (the menus)
std::string g_root;              // the account save's host folder (UTF-8), known from the first path the game asks for
std::string g_active = kAuto;    // the folder the game's "000" means
std::string g_state;             // committed Global/chapter/route data for this checkpoint, if any
std::string g_before_new;        // the slot in use before New Game moved to an empty one (Continue goes back to it)
bool g_had_save = false;         // the slot in use was seen with a save: when it has none any more, it was deleted
Pending g_pending = kPendNone;   // what the game's next write to the save does first
std::string g_target;
// Delete Save commits the removal of Auto, then recreates the directory and writes Global.
// Keep both commits on the confirmed file, independent of the playthrough in use.
enum class DeleteStep { None, Confirmed, Removing, Resetting };
DeleteStep g_delete_step = DeleteStep::None;
std::string g_delete_slot;
bool g_checkpoint_written = false;      // this transaction wrote the game's Auto file
Clock::time_point g_deadline;
Clock::time_point g_pick_at{};          // when a slot was picked for Save ([fefw] save_prompt_files)
bool g_prompt_armed = false;            // the next read of 000/Auto is the prompt box's (one read per Save or Load pick)
std::string g_box_slot;                 // the slot that box is to show
bool g_close_list = false;              // a save to another slot is done: the list closes (rows_close); rows refuse A meanwhile
bool g_prompt_made = false;             // "<root>/prompt" may exist (prompt_drop removes it)
Clock::time_point g_written_at{};       // the game's last write to the save
std::string g_load_slot;               // the slot whose save the game's Continue prompt is showing for the Load list
std::atomic<uint64_t> g_writes{0};     // the game's writes to its save so far (saveslot_writes)
std::vector<std::string> g_cache;      // the slots, for the labels
Clock::time_point g_cache_at;
bool g_cache_ok = false;

template <class T> bool rd(uint64_t a, T* out) {
    if (!a || !mem::is_mapped(a, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(T));
    return true;
}
template <class T> void wr(uint64_t a, T v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(T)); }
uint64_t call(::Ctx* c, uint64_t fn, std::initializer_list<uint64_t> args) {
    const ::Ctx saved = *c;
    int i = 0;
    for (uint64_t a : args) c->x[i++] = a;
    dispatch_call(c, fn);
    const uint64_t r = c->x[0];
    *c = saved;
    return r;
}
void pass(::Ctx* c, uint64_t fn) {
    const uint64_t lr = c->x[30], self = c->fn;
    dispatch_call(c, fn);
    c->x[30] = lr;
    c->fn = self;
}

std::string describe_by_files(const std::string& slot);

// ---- the folders (g_mu held) -------------------------------------------------------------------------------------------------------------
bool slot_name(const std::string& s) { return s.size() == 3 && std::all_of(s.begin(), s.end(), [](char ch) { return ch >= '0' && ch <= '9'; }); }
bool auto_name(const std::string& s) { return s == kAuto || (s.size() == 7 && s.starts_with(kAuto) && slot_name(s.substr(4))); }
bool loadable_name(const std::string& s) { return auto_name(s) || slot_name(s); }
std::string auto_slot(int i) {
    char name[16];
    std::snprintf(name, sizeof name, "Auto%03d", i);
    return name;
}
stdfs::path root_path() { return stdfs::path(std::u8string(g_root.begin(), g_root.end())); }      // g_root is UTF-8
stdfs::path dir_of(const std::string& slot) { return root_path() / slot; }
bool has_save(const std::string& slot) {
    std::error_code ec;
    return stdfs::is_regular_file(dir_of(slot) / "Auto", ec);
}
// Include damaged manual files here so they can still be replaced or deleted.
std::vector<std::string> scan() {
    std::vector<std::string> out;
    if (g_root.empty()) return out;
    std::error_code ec;
    // The checkpoint file's write time survives folder renames and note edits.
    // Keep manual files in slot order, after autosaves in reverse commit order.
    std::vector<std::pair<stdfs::file_time_type, std::string>> history;
    for (stdfs::directory_iterator it(root_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::string name = it->path().filename().string();
        if (!loadable_name(name) || !has_save(name)) continue;
        if (slot_name(name)) out.push_back(name);
        else {
            std::error_code err;
            history.emplace_back(stdfs::last_write_time(it->path() / "Auto", err), name);
        }
    }
    std::sort(out.begin(), out.end());
    std::sort(history.begin(), history.end(), std::greater<>());
    std::vector<std::string> all;
    for (const auto& entry : history) all.push_back(entry.second);
    all.insert(all.end(), out.begin(), out.end());
    return all;
}
const std::vector<std::string>& slots() {
    const Clock::time_point now = Clock::now();
    if (!g_cache_ok || now - g_cache_at > std::chrono::milliseconds(500)) {
        g_cache = scan();
        g_cache_at = now;
        g_cache_ok = true;
    }
    return g_cache;
}
bool has_manual() {
    const auto& all = slots();
    return !all.empty() && slot_name(all.back());
}
// The lowest folder number that holds no save, other than the ones in `skip`.
std::string next_free(std::initializer_list<std::string_view> skip = {}) {
    for (int i = 0; i < 1000; ++i) {
        char b[8];
        std::snprintf(b, sizeof b, "%03d", i);
        if (std::find(skip.begin(), skip.end(), std::string_view(b)) != skip.end()) continue;
        if (!has_save(b)) return b;
    }
    return std::string();   // every folder holds a save
}
// A non-checkpoint commit is a complete working snapshot. It belongs to the
// exact source checkpoint, not to any future save that reuses the slot number.
bool same_checkpoint(const stdfs::path& a, const stdfs::path& b) {
    std::error_code ec;
    if (!stdfs::exists(a, ec)) return !ec && !stdfs::exists(b, ec) && !ec;
    std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
    char x[4096], y[4096];
    while (left && right) {
        left.read(x, sizeof x);
        right.read(y, sizeof y);
        if (left.gcount() != right.gcount() || std::memcmp(x, y, static_cast<size_t>(left.gcount()))) return false;
    }
    return left.eof() && right.eof() && !left.bad() && !right.bad();
}

const std::string& committed_slot() { return g_state.empty() ? g_active : g_state; }

void resume_state(const std::string& slot) {
    g_staged = false;
    g_state.clear();
    if (g_root.empty() || !loadable_name(slot)) return;
    const std::string state = slot + ".state";
    std::error_code ec;
    if (stdfs::is_directory(dir_of(state), ec) && same_checkpoint(dir_of(slot) / "Auto", dir_of(state) / "Auto"))
        g_state = state;
}

void set_active(const std::string& slot, bool reload_global = true) {
    resume_state(slot);
    if (slot == g_active) return;
    g_active = slot;
    if (reload_global) g_global_stale = true;  // copying the current playthrough keeps the same Global
    g_had_save = !g_root.empty() && has_save(slot);
    g_cache_ok = false;
    if (!loadable_name(slot)) return;
    std::string err;
    if (!config_write("fefw", "save_slot", slot, &err)) NXLOG_W(kTag, "cannot write [fefw] save_slot: %s", err.c_str());
}
// ---- notes (#277) ---------------------------------------------------------------------------------------------------------------------
constexpr const char* kNoteFile = "note.txt";
constexpr const char* kHeroFile = "hero.txt";   // the name the player gave the hero in this slot's playthrough (keep_hero_name)
// UTF-8 cut to at most n bytes without splitting a character.
std::string utf8_cut(std::string s, size_t n) {
    if (s.size() <= n) return s;
    size_t k = n;
    while (k > 0 && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80) --k;
    s.resize(k);
    return s;
}
// Writes (or, for "", removes) the slot's note. g_mu held.
void write_note(const std::string& slot, const std::string& text) {
    std::error_code ec;
    const stdfs::path at = dir_of(slot) / kNoteFile;
    if (text.empty()) {
        stdfs::remove(at, ec);
        NXLOG_I(kTag, "note of slot %s removed", slot.c_str());
        return;
    }
    std::ofstream f(at, std::ios::binary | std::ios::trunc);
    f << text << "\n";
    if (!f) NXLOG_W(kTag, "cannot write the note of slot %s", slot.c_str());
    else NXLOG_I(kTag, "note of slot %s: %s", slot.c_str(), text.c_str());
}
// The note as the keyboard gave it: one line, no control characters, at most kNoteMax characters.
std::string clean_note(const std::string& in) {
    std::string out;
    size_t chars = 0;
    if (in.size() >= 2 && ((static_cast<unsigned char>(in[0]) == 0xFF && static_cast<unsigned char>(in[1]) == 0xFE) ||
                           (static_cast<unsigned char>(in[0]) == 0xFE && static_cast<unsigned char>(in[1]) == 0xFF)))
        return out;   // a UTF-16 file (Notepad's "Unicode"): not read
    for (size_t i = 0; i < in.size() && chars < kNoteMax;) {
        const unsigned char ch = static_cast<unsigned char>(in[i]);
        size_t len = ch < 0x80 ? 1 : (ch >> 5) == 6 ? 2 : (ch >> 4) == 14 ? 3 : (ch >> 3) == 30 ? 4 : 0;
        for (size_t k = 1; len && k < len; ++k)   // every continuation byte there
            if (i + k >= in.size() || (static_cast<unsigned char>(in[i + k]) & 0xC0) != 0x80) len = 0;
        if (len == 0) {      // not UTF-8 (an ANSI file's "ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â©"): a question mark
            out += '?';
            ++i;
        } else if (ch < 0x20 || ch == 0x7f) {
            out += ' ';
            ++i;
        } else {
            out.append(in, i, len);
            i += len;
        }
        ++chars;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    return out;
}
// The slot's note, one line ("" for none), cleaned as the keyboard's is (it may be written by hand). g_mu held.
std::string read_note(const std::string& slot) {
    if (!g_notes || g_root.empty()) return {};
    std::ifstream f(dir_of(slot) / kNoteFile, std::ios::binary);
    if (!f) return {};
    std::string line;
    std::getline(f, line);
    if (line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);   // a BOM from a text editor
    return clean_note(utf8_cut(line, 160));
}

// A save file's header (not compressed; the same in Auto, Chapter_* and Route_*, read from the user's files): the magic 0xCDEFBCDD at 0,
// then at 0x28 the route's number, the part and the chapter (Chapter_Kai_1_6: 1, 1, 6; Chapter_Ism_0_2: 9, 0, 2), at 0x54 the play time
// (hours as 16 bits, minutes, seconds) and at 0x58 when it was saved (year as 16 bits, month, day, hour, minute, second).
uint64_t save_stamp(const uint8_t* header) {
    uint64_t stamp = header[0x58] | header[0x59] << 8;
    for (int i = 0x5a; i <= 0x5e; ++i) stamp = (stamp << 8) | header[i];
    return stamp;
}
struct SaveInfo {
    uint64_t stamp = 0;
    bool ok = false;
    int route = 0, part = 0, chapter = 0, hours = 0, minutes = 0, seconds = 0, year = 0, month = 0, day = 0, hour = 0, minute = 0;
};
SaveInfo read_info(const stdfs::path& file) {
    SaveInfo v;
    uint8_t b[0x60] = {};
#ifdef _WIN32
    // Shared for delete too: the journalled save's commit renames files in this folder on the game's threads while the list reads them
    // (fs_volume.cpp opens the same way); _wfopen's share mode would make that rename fail.
    const HANDLE h = CreateFileW(file.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return v;
    DWORD got = 0;
    const bool read_ok = ReadFile(h, b, sizeof b, &got, nullptr) != 0;
    CloseHandle(h);
    const size_t n = read_ok ? got : 0;
#else
    FILE* f = std::fopen(file.string().c_str(), "rb");
    if (!f) return v;
    const size_t n = std::fread(b, 1, sizeof b, f);
    std::fclose(f);
#endif
    if (n != sizeof b || b[0] != 0xdd || b[1] != 0xbc || b[2] != 0xef || b[3] != 0xcd) return v;
    v.route = b[0x28], v.part = b[0x29], v.chapter = b[0x2a];
    v.hours = b[0x54] | b[0x55] << 8, v.minutes = b[0x56], v.seconds = b[0x57];
    v.year = b[0x58] | b[0x59] << 8, v.month = b[0x5a], v.day = b[0x5b], v.hour = b[0x5c], v.minute = b[0x5d];
    v.ok = v.minutes < 60 && v.seconds < 60 && v.month >= 1 && v.month <= 12 && v.day >= 1 && v.day <= 31 && v.hour < 24 && v.minute < 60;
    if (v.ok) v.stamp = save_stamp(b);
    return v;
}
// The report can be readable even if the actual save was truncated. Both blocks
// store an FNV-1 checksum of the uncompressed bytes at offset 8.
uint32_t save_checksum(const uint8_t* data, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h * 16777619u) ^ data[i];
    return h;
}
// Return the in-game save timestamp, or zero if this file cannot be used for Continue.
uint64_t checked_save(const stdfs::path& file) {
    constexpr uint32_t magic = 0xcdefbcdd;
    constexpr size_t limit = 64u << 20;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return 0;
    const auto size = in.tellg();
    if (size <= 0x124 || size > limit) return 0;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return 0;
    auto word = [&](size_t offset) {
        uint32_t v;
        std::memcpy(&v, bytes.data() + offset, sizeof v);
        return v;
    };
    if (word(0) != magic || word(4) != 0xe0 || word(8) != save_checksum(bytes.data() + 0x20, 0xe0) ||
        word(0x100) != bytes.size() - 0x104 || word(0x104) != magic || word(0x108) != bytes.size() - 0x124) return 0;
    const auto* frame = bytes.data() + 0x124;
    const size_t compressed = bytes.size() - 0x124;
    const auto length = ZSTD_getFrameContentSize(frame, compressed);
    if (!length || length > limit) return 0;  // includes unknown size and invalid frame
    std::vector<uint8_t> raw(static_cast<size_t>(length));
    if (ZSTD_decompress(raw.data(), raw.size(), frame, compressed) != length ||
        save_checksum(raw.data(), raw.size()) != word(0x10c)) return 0;
    return save_stamp(bytes.data());
}

// Auto always wins. When it is unavailable, move only the newest valid
// manual file to the cursor's first position and leave the others in slot order.
std::vector<std::string> load_files(const stdfs::path& root, const std::vector<std::string>& files, bool title) {
    std::vector<std::string> out;
    uint64_t newest = 0;
    size_t first = 0;
    for (const auto& slot : files) {
        const auto stamp = checked_save(root / slot / "Auto");
        if (!stamp) continue;
        if (stamp > newest) newest = stamp, first = out.size();
        out.push_back(slot);
    }
    if (title && first && !auto_name(out.front())) std::rotate(out.begin(), out.begin() + first, out.begin() + first + 1);
    return out;
}

std::string preferred_slot() {
    const auto files = scan();
    for (const auto& name : files) {
        if (!auto_name(name)) break;
        if (checked_save(dir_of(name) / "Auto")) return name;
    }
    auto manual = files;
    std::erase_if(manual, auto_name);
    const auto valid = load_files(root_path(), manual, true);
    if (!valid.empty()) return valid.front();
    // Keep an unreadable Auto out of the game's boot read. New Game writes
    // to its staging folder until its first complete save.
    return has_save(kAuto) ? kNew : kAuto;
}
// ---- the routes' names ---------------------------------------------------------------------------------------------------------------------
// The save's files name a route by a short code ("Chapter_Dit_1_4"); the game's name for its lord is the message MPID_<name> of
// Msg/<language>/Person.msbt.zst (MsgStdBn), read from the RomFS the game sees, so it follows the game's language and no text of the
// game is kept here. A code with no known label, or a file that does not read, keeps the code.
struct RouteLabel {
    const char* code;
    const char* label;
};
constexpr RouteLabel kRouteLabels[] = {{"Ism", "MPID_Ishmal"},   {"Kai", "MPID_Kai"},    {"Dit", "MPID_Ditlih"},
                                       {"Led", "MPID_Leda"},     {"Seo", "MPID_Seodola"}, {"Anh", "MPID_Anhatolyah"},
                                       {"Bel", "MPID_Beltran"},  {"Orh", "MPID_Orhel"},  {"Tal", "MPID_Talimun"}};
// The game's message folder for the console language ([system] language).
const char* msg_folder() {
    using L = services::Language;
    switch (services::profile().language) {
        case L::Japanese: return "JPja";
        case L::French: return "EUfr";
        case L::German: return "EUde";
        case L::Italian: return "EUit";
        case L::Spanish: return "EUes";
        case L::Chinese: case L::SimplifiedChinese: return "CNzh";
        case L::Korean: return "KRko";
        case L::Taiwanese: case L::TraditionalChinese: return "TWzh";
        case L::BritishEnglish: return "EUen";
        case L::CanadianFrench: return "USfr";
        case L::LatinAmericanSpanish: return "USes";
        default: return "USen";
    }
}
void put_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) out += static_cast<char>(0xC0 | cp >> 6), out += static_cast<char>(0x80 | (cp & 0x3F));
    else if (cp < 0x10000) out += static_cast<char>(0xE0 | cp >> 12), out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)), out += static_cast<char>(0x80 | (cp & 0x3F));
    else out += static_cast<char>(0xF0 | cp >> 18), out += static_cast<char>(0x80 | (cp >> 12 & 0x3F)), out += static_cast<char>(0x80 | (cp >> 6 & 0x3F)),
         out += static_cast<char>(0x80 | (cp & 0x3F));
}
// The messages of an MsgStdBn file whose labels are wanted, as UTF-8 with the control tags left out. Empty on anything unexpected.
std::map<std::string, std::string> msbt_texts(const std::vector<uint8_t>& b, const std::vector<std::string>& wanted) {
    std::map<std::string, std::string> out;
    if (b.size() < 0x20 || std::memcmp(b.data(), "MsgStdBn", 8) != 0) return out;
    const bool be = b[8] == 0xFE && b[9] == 0xFF;
    const int enc = b[0xC];   // 0 UTF-8, 1 UTF-16
    auto u16 = [&](size_t at) -> uint32_t { return at + 2 > b.size() ? 0 : be ? (b[at] << 8 | b[at + 1]) : (b[at + 1] << 8 | b[at]); };
    auto u32 = [&](size_t at) -> uint32_t {
        return at + 4 > b.size() ? 0 : be ? (uint32_t(b[at]) << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3])
                                         : (uint32_t(b[at + 3]) << 24 | b[at + 2] << 16 | b[at + 1] << 8 | b[at]);
    };
    size_t lbl = 0, txt = 0, lbl_n = 0, txt_n = 0;
    size_t at = 0x20;
    for (uint32_t i = 0, n = u16(0xE); i < n && at + 0x10 <= b.size(); ++i) {
        const uint32_t size = u32(at + 4);
        if (std::memcmp(&b[at], "LBL1", 4) == 0) lbl = at + 0x10, lbl_n = size;
        if (std::memcmp(&b[at], "TXT2", 4) == 0) txt = at + 0x10, txt_n = size;
        at = (at + 0x10 + size + 15) & ~size_t{15};
    }
    if (!lbl || !txt || lbl + lbl_n > b.size() || txt + txt_n > b.size()) return out;
    const uint32_t groups = u32(lbl), msgs = u32(txt);
    for (uint32_t g = 0; g < groups && g < 4096; ++g) {
        uint32_t count = u32(lbl + 4 + 8 * g), p = u32(lbl + 8 + 8 * g);
        for (uint32_t k = 0; k < count && lbl + p < lbl + lbl_n; ++k) {
            const size_t len = b[lbl + p];
            if (lbl + p + 1 + len + 4 > lbl + lbl_n) break;
            const std::string name(reinterpret_cast<const char*>(&b[lbl + p + 1]), len);
            const uint32_t idx = u32(lbl + p + 1 + len);
            p += static_cast<uint32_t>(1 + len + 4);
            if (idx >= msgs || std::find(wanted.begin(), wanted.end(), name) == wanted.end()) continue;
            const size_t from = txt + u32(txt + 4 + 4 * idx), to = idx + 1 < msgs ? txt + u32(txt + 8 + 4 * idx) : txt + txt_n;
            if (from > to || to > txt + txt_n) continue;
            std::string text;
            if (enc == 1) {
                for (size_t q = from; q + 1 < to;) {
                    uint32_t ch = u16(q);
                    q += 2;
                    if (ch == 0) break;
                    if (ch == 0x0E) {          // a tag: group, type, parameter size, parameters
                        const uint32_t psize = u16(q + 4);
                        q += 6 + psize;
                        continue;
                    }
                    if (ch == 0x0F) {          // a tag's end: group, type
                        q += 4;
                        continue;
                    }
                    if (ch >= 0xD800 && ch < 0xE000) {     // a surrogate: a pair makes one character, anything else is dropped
                        const uint32_t lo = q + 1 < to ? u16(q) : 0;
                        if (ch >= 0xDC00 || lo < 0xDC00 || lo >= 0xE000) continue;
                        ch = 0x10000 + ((ch - 0xD800) << 10) + (lo - 0xDC00), q += 2;
                    }
                    put_utf8(text, ch);
                }
            } else if (enc == 0) {
                for (size_t q = from; q < to && b[q] != 0; ++q) text += static_cast<char>(b[q]);
            }
            if (!text.empty()) out[name] = text;
        }
    }
    return out;
}
// The route code's name in the game's language (the message of its label); the code itself when there is none. Any thread (it locks itself).
std::string route_name(const std::string& code) {
    static std::mutex mu;
    static bool loaded = false;
    static std::map<std::string, std::string> names;   // code -> name
    std::lock_guard<std::mutex> lk(mu);
    if (!loaded) {
        loaded = true;
        std::vector<std::string> wanted;
        for (const RouteLabel& r : kRouteLabels) wanted.push_back(r.label);
        std::map<std::string, std::string> texts;
        for (const char* folder : {msg_folder(), "USen"}) {
            std::vector<uint8_t> z;
            if (!services::read_romfs_file(std::string("/Msg/") + folder + "/Person.msbt.zst", z, 16ull << 20)) continue;
            const unsigned long long n = ZSTD_getFrameContentSize(z.data(), z.size());
            if (n == ZSTD_CONTENTSIZE_ERROR || n == ZSTD_CONTENTSIZE_UNKNOWN || n > (16ull << 20)) continue;
            std::vector<uint8_t> raw(static_cast<size_t>(n));
            if (ZSTD_isError(ZSTD_decompress(raw.data(), raw.size(), z.data(), z.size()))) continue;
            texts = msbt_texts(raw, wanted);
            if (!texts.empty()) break;
        }
        for (const RouteLabel& r : kRouteLabels)
            if (auto it = texts.find(r.label); it != texts.end()) names[r.code] = clean_note(it->second);
        NXLOG_I(kTag, "route names from the game's Person messages (%s): %zu of %zu", msg_folder(), names.size(), std::size(kRouteLabels));
    }
    for (const auto& [k, v] : names)
        if (k.size() == code.size() && std::equal(k.begin(), k.end(), code.begin(), [](char a, char c) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(c)); })) return v;
    return code;
}

// The hero's route ("Ism") reads the name the player gave him in this slot's playthrough, once there is one (hero.txt); before the naming
// scene, and in a slot from before this was kept, the game's default name.
std::string slot_route_name(const std::string& slot, const std::string& code) {
    if (code.size() == 3 && std::tolower(static_cast<unsigned char>(code[0])) == 'i' && std::tolower(static_cast<unsigned char>(code[1])) == 's' &&
        std::tolower(static_cast<unsigned char>(code[2])) == 'm') {
        std::ifstream f(dir_of(slot) / kHeroFile, std::ios::binary);
        std::string line;
        if (f && std::getline(f, line)) {
            const std::string name = clean_note(line);
            if (!name.empty()) return name;
        }
    }
    return route_name(code);
}
// "<name> 1-6": the route is the one in the slot's chapter file for that part and chapter ("Chapter_Kai_1_6"), named as the game names it;
// without such a file, "Ch. 1-6". Two routes can be at the same part and chapter (Chapter_Kai_1_6 and Chapter_Dit_1_6): the file whose
// header names the same route as Auto's is the one played last (#329). A file whose header reads with another route is never the label;
// among files whose header doesn't read, the newest; with none, "Ch. 1-6".
std::string chapter_name(const std::string& slot, const SaveInfo& v) {
    char want[24], buf[64];
    std::snprintf(want, sizeof want, "_%d_%d", v.part, v.chapter);
    std::string pick, newest;
    stdfs::file_time_type newest_t{};
    std::error_code ec;
    for (stdfs::directory_iterator it(dir_of(slot), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("Chapter_", 0) != 0 || name.size() <= 8 + std::strlen(want) || name.compare(name.size() - std::strlen(want), std::string::npos, want) != 0)
            continue;
        const std::string who = name.substr(8, name.size() - 8 - std::strlen(want));
        if (who.empty() || who.find('_') != std::string::npos) continue;
        const SaveInfo c = read_info(it->path());
        if (c.ok && c.route == v.route) {
            pick = who;
            break;
        }
        if (c.ok) continue;
        std::error_code tec;
        const stdfs::file_time_type t = it->last_write_time(tec);
        if (!tec && (newest.empty() || t > newest_t)) newest = who, newest_t = t;
        else if (newest.empty()) newest = who;
    }
    if (pick.empty()) pick = newest;
    if (!pick.empty()) {
        std::snprintf(buf, sizeof buf, "%s %d-%d", utf8_cut(slot_route_name(slot, pick), 24).c_str(), v.part, v.chapter);
        return buf;
    }
    std::snprintf(buf, sizeof buf, "Ch. %d-%d", v.part, v.chapter);
    return buf;
}
// A row's value, "Kai 1-6  10:19:23" (chapter, play time), and for the help line when it was saved, "2026-11-11 18:18".
std::string describe(const std::string& slot, std::string* saved = nullptr) {
    const SaveInfo v = read_info(dir_of(slot) / "Auto");
    if (v.ok) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "%s  %d:%02d:%02d", chapter_name(slot, v).c_str(), v.hours, v.minutes, v.seconds);
        if (saved) {
            char when[40];
            std::snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", v.year, v.month, v.day, v.hour, v.minute);
            *saved = when;
        }
        return buf;
    }
    return describe_by_files(slot);
}
// The same from the files' names and times, for a save whose header does not read as expected.
std::string describe_by_files(const std::string& slot) {
    std::error_code ec;
    std::string chapter;
    stdfs::file_time_type best{};
    for (stdfs::directory_iterator it(dir_of(slot), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("Chapter_", 0) != 0) continue;
        std::error_code tec;      // the loop's own ec would end the scan at a file whose time doesn't read
        const stdfs::file_time_type t = it->last_write_time(tec);
        if (!chapter.empty() && t <= best) continue;
        best = t;
        char who[24] = {};
        int a = 0, b = 0;
        if (std::sscanf(name.c_str(), "Chapter_%23[A-Za-z]_%d_%d", who, &a, &b) == 3) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "%s %d-%d", utf8_cut(slot_route_name(slot, who), 24).c_str(), a, b);
            chapter = buf;
        } else chapter = name.substr(8);
    }
    std::string out = chapter.empty() ? std::string("Saved") : chapter;
    const stdfs::file_time_type ft = stdfs::last_write_time(dir_of(slot) / "Auto", ec);
    if (!ec) {
        const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(ft - stdfs::file_time_type::clock::now() + std::chrono::system_clock::now());
        const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
        std::tm tmv{};
#ifdef _WIN32
        localtime_s(&tmv, &tt);
#else
        localtime_r(&tt, &tmv);
#endif
        char buf[32];
        std::snprintf(buf, sizeof buf, "  %d/%d %02d:%02d", tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
        out += buf;
    }
    return out;
}

// A slot without a save cannot be continued or deleted: after a New Game that was backed out of, the slot before it is in use again.
void back_to_saved() {
    if (g_root.empty() || checked_save(dir_of(g_active) / "Auto")) return;
    if (!g_before_new.empty() && checked_save(dir_of(g_before_new) / "Auto")) set_active(g_before_new);
    else set_active(preferred_slot());
}
// The slot Continue and Delete Save stand for.
std::string loadable() {
    if (has_save(g_active)) return g_active;
    if (!g_before_new.empty() && has_save(g_before_new)) return g_before_new;
    const std::vector<std::string>& all = slots();
    return all.empty() ? g_active : all.front();
}

// A manual .bak is a user-visible backup, even after a deliberate delete.
// Keep incomplete manual replacements distinct so startup never resurrects it.
std::string rollback_name(const std::string& target) {
    return target + (slot_name(target) ? ".replacing" : ".bak");
}

bool recover_replacement(const std::string& target) {
    const auto dst = dir_of(target), old = dir_of(rollback_name(target));
    std::error_code ec;
    if (!stdfs::exists(old, ec)) return !ec;
    if (!stdfs::is_directory(old, ec)) return false;
    const bool installed = stdfs::exists(dst, ec);
    if (ec) return false;
    if (!installed) {
        stdfs::rename(old, dst, ec);
        if (!ec) NXLOG_I(kTag, "Recovered interrupted replacement of %s", target.c_str());
    } else if (slot_name(target)) {
        stdfs::rename(old, dir_of(target + ".bak"), ec);
    } else {
        // Leave both copies for recovery if the installed checkpoint is unreadable.
        if (auto_name(target) && !checked_save(dst / "Auto")) return false;
        stdfs::remove_all(old, ec);
    }
    return !ec;
}

// The guest filesystem journal finishes before the folder swap. Repair the
// gap between its two renames before deciding which slots are available.
void recover_replacements() {
    std::error_code ec;
    std::vector<std::string> targets;
    for (stdfs::directory_iterator it(root_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const auto name = it->path().filename().string();
        if (!name.ends_with(".bak") && !name.ends_with(".replacing")) continue;
        const auto target = name.substr(0, name.rfind('.'));
        // The legacy Auto is never a rotation target. Leave its backups alone.
        if (target == kAuto || name != rollback_name(target)) continue;
        if (auto_name(target) && !has_save(name)) continue;
        if (loadable_name(target) || (target.ends_with(".state") && loadable_name(target.substr(0, target.size() - 6))))
            targets.push_back(target);
    }
    for (const auto& target : targets)
        if (!recover_replacement(target)) NXLOG_W(kTag, "Cannot recover interrupted replacement of %s", target.c_str());
}

void discard_state(const std::string& slot) {
    std::error_code ec;
    stdfs::remove_all(dir_of(slot + ".state"), ec);
    if (ec) NXLOG_W(kTag, "Cannot remove committed state for %s", slot.c_str());
}

bool publish(const std::string& from, const std::string& target) {
    const auto dst = dir_of(target), old = dir_of(rollback_name(target));
    std::error_code ec;
    if (!recover_replacement(target)) return false;
    const bool existed = stdfs::exists(dst, ec);
    if (ec) return false;
    if (existed) {
        if (slot_name(target)) {
            stdfs::remove_all(dir_of(target + ".bak"), ec);
            if (ec) return false;
        }
        stdfs::rename(dst, old, ec);
        if (ec) return false;
    }
    stdfs::rename(dir_of(from), dst, ec);
    if (ec) {
        if (existed && !recover_replacement(target)) NXLOG_E(kTag, "Cannot roll back %s", target.c_str());
        return false;
    }
    if (loadable_name(target)) discard_state(target);
    if (existed && !recover_replacement(target)) NXLOG_W(kTag, "Cannot finalize replacement of %s", target.c_str());
    return true;
}

bool prepare_copy(const std::string& work) {
    std::error_code ec;
    const auto dst = dir_of(work);
    stdfs::remove_all(dst, ec);
    if (ec) return false;
    const auto src = dir_of(g_staged ? kWorking : committed_slot());
    const bool exists = stdfs::exists(src, ec);
    if (ec) return false;
    if (exists) stdfs::copy(src, dst, stdfs::copy_options::recursive, ec);
    else stdfs::create_directories(dst, ec);
    if (ec) return false;
    if (work != kManual || g_active != g_target) stdfs::remove(dst / kNoteFile, ec);
    else if ((g_staged || !g_state.empty()) && stdfs::exists(dir_of(g_active) / kNoteFile, ec))
        stdfs::copy_file(dir_of(g_active) / kNoteFile, dst / kNoteFile, stdfs::copy_options::overwrite_existing, ec);
    return !ec;
}

// Preserve independent commits when renumbering a legacy save or archiving
// old checkpoints after the user reduces the history limit.
void move_checkpoint(const std::string& slot, const stdfs::path& dest, std::error_code& ec) {
    const auto state = dir_of(slot + ".state");
    auto moved_state = dest;
    moved_state += ".state";
    const bool has_state = stdfs::exists(state, ec);
    if (ec) return;
    if (has_state) {
        stdfs::rename(state, moved_state, ec);
        if (ec) return;
    }
    stdfs::rename(dir_of(slot), dest, ec);
    if (ec && has_state) {
        std::error_code rollback;
        stdfs::rename(moved_state, state, rollback);
        if (rollback) NXLOG_W(kTag, "Cannot restore committed state for %s", slot.c_str());
    }
}

// Only a successfully committed, readable checkpoint consumes a position. The
// original Auto is counted in the history, but left alone on read-only launches.
bool finish_auto(const std::string& work) {
    const auto file = dir_of(work) / "Auto";
    if (!checked_save(file)) return false;
    auto history = scan();
    std::erase_if(history, slot_name);
    std::error_code ec;
    if (!history.empty()) {
        // Preserve commit order even on rapid writes or a backwards clock change.
        const auto previous = stdfs::last_write_time(dir_of(history.front()) / "Auto", ec);
        if (ec) return false;
        const auto now = stdfs::last_write_time(file, ec);
        if (ec) return false;
        if (now <= previous) {
            stdfs::last_write_time(file, previous + std::chrono::seconds(1), ec);
            if (ec) return false;
        }
    }

    // If the limit was lowered, keep the newest N-1 checkpoints and archive
    // the excess only after the replacement has been safely installed.
    const size_t limit = static_cast<size_t>(g_autosave_count);
    const bool full = history.size() >= limit;
    std::string target;
    if (full && history.back() != kAuto) target = history.back();
    // The old format may coexist with a full set of numbered checkpoints
    // after an import. Never require a nonexistent Auto1000 to migrate it.
    if (history.size() > kMaxAutosaves && history.back() == kAuto) target = history[history.size() - 2];
    const bool legacy = has_save(kAuto);
    if (target.empty()) {
        // Reserve Auto000 for migration when both snapshots fit.
        for (int i = legacy && !full ? 1 : 0; i < kMaxAutosaves; ++i) {
            auto candidate = auto_slot(i);
            if (!stdfs::exists(dir_of(candidate), ec) && !ec) {
                target = candidate;
                break;
            }
        }
    }
    if (target.empty() || !publish(work, target)) return false;
    std::erase(history, target);
    while (history.size() >= limit) {
        const auto& excess = history.back();
        const auto archive = root_path() / "autosave-archive";
        stdfs::create_directories(archive, ec);
        if (!ec) {
            auto dest = archive / excess;
            for (int i = 1; stdfs::exists(dest, ec) && !ec; ++i) dest = archive / (excess + "." + std::to_string(i));
            if (!ec) move_checkpoint(excess, dest, ec);
        }
        if (ec) NXLOG_W(kTag, "Cannot archive %s: %s", excess.c_str(), ec.message().c_str());
        history.pop_back();
    }
    if (legacy && has_save(kAuto)) {
        for (int i = 0; i < kMaxAutosaves; ++i) {
            const auto dest = dir_of(auto_slot(i));
            if (stdfs::exists(dest, ec) || ec) continue;
            move_checkpoint(kAuto, dest, ec);
            if (ec) NXLOG_W(kTag, "Cannot migrate Auto: %s", ec.message().c_str());
            break;
        }
    }
    set_active(target, false);
    g_had_save = true;
    g_cache_ok = false;
    g_before_new.clear();
    NXLOG_I(kTag, "Autosave: checkpoint committed to %s", target.c_str());
    return true;
}

// All writes, including Global before Auto, go to the same folder. Never fall back to writing a manual file on error.
bool begin_write() {
    if (g_pending == kConfirmed) {
        if (Clock::now() > g_deadline || !slot_name(g_target) || !prepare_copy(kManual)) {
            g_pending = kPendNone;
            return false;
        }
        g_pending = kWriting;
        g_checkpoint_written = false;
    }
    if (g_pending == kWriting || g_active == kNew || g_staged) return true;
    if (!prepare_copy(kWorking)) return false;
    g_staged = true;
    return true;
}

std::string finish_manual() {
    g_pending = kPendNone;
    if (!has_save(kManual) || !slot_name(g_target)) return {};
    std::string dest = g_target;
    if (!publish(kManual, dest)) {
        dest = next_free({g_target, g_active});
        if (dest.empty() || !publish(kManual, dest)) return {};
        NXLOG_W(kTag, "Save: slot %s unavailable, saved in %s instead", g_target.c_str(), dest.c_str());
    }
    set_active(dest, false);
    g_had_save = true;
    g_cache_ok = false;
    g_close_list = true;
    NXLOG_I(kTag, "Save: saved to slot %s", dest.c_str());
    return dest;
}

bool after_commit(const std::string& root, bool success) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (root != g_root) return true;
    if (g_delete_step == DeleteStep::Removing || g_delete_step == DeleteStep::Resetting) {
        if (g_delete_step == DeleteStep::Removing && success && !has_save(g_delete_slot)) {
            g_delete_step = DeleteStep::Resetting;
            std::error_code ec;
            discard_state(g_delete_slot);
            stdfs::remove(dir_of(g_delete_slot) / kNoteFile, ec);
            stdfs::remove(dir_of(g_delete_slot) / kHeroFile, ec);
            g_cache_ok = false;
            NXLOG_I(kTag, "Delete Save: removed slot %s", g_delete_slot.c_str());
            return true;
        }
        g_delete_step = DeleteStep::None;
        if (g_delete_slot != g_active) g_global_stale = true;
        g_delete_slot.clear();
        return success;
    }
    const bool checkpoint = g_checkpoint_written;
    g_checkpoint_written = false;
    if (g_pending != kWriting) {
        if (!success) {
            g_staged = false;
            return false;
        }
        if (!checkpoint) {
            // New Game already has a private folder. A no-op mount commit
            // must not publish an unrelated or abandoned staging folder.
            if (!g_staged) return true;
            g_staged = false;
            const auto state = g_active + ".state";
            if (!publish(kWorking, state)) {
                NXLOG_E(kTag, "Cannot commit auxiliary save data for %s", g_active.c_str());
                return false;
            }
            g_state = state;
            return true;
        }
        if (finish_auto(g_active == kNew ? kNew : kWorking)) return true;
        g_staged = false;
        NXLOG_E(kTag, "Cannot publish autosave. The last checkpoint is unchanged");
        return false;
    }
    if (!success) {
        g_pending = kPendNone;
        return false;
    }
    if (!checkpoint) return true;  // a separate Global commit
    if (!finish_manual().empty()) return true;
    NXLOG_E(kTag, "Cannot publish save %s. The new files remain in %s", g_target.c_str(), kManual);
    return false;
}

// The name the player gave the hero, as the game holds it: one std::string (libc++) at main + 0x2243348, filled by the naming scene
// (0x7100c12480, after the game's keyboard; an empty answer gives the default name, MPID_Ishmal) and loaded back with a save. Empty
// before the naming scene. Read when the game writes its save and kept beside it as hero.txt (one line), so that slot's rows on his route
// show it; a save from before the naming scene writes none. g_mu held.
// After New Game the string may still hold the playthrough played before it (the game may clear it only at its naming scene): it is
// trusted again once a save sees it empty or different from what it held at New Game, or after a Continue / Load.
const auto& kHeroName = g_build.saveslot.kHeroName;
bool g_hero_trusted = true;
std::string g_hero_at_new_game;
std::string hero_in_memory() {
    const uint64_t at = g_base + kHeroName;
    uint8_t b0 = 0;
    if (!g_base || !rd(at, &b0)) return {};
    std::string name;
    if (b0 & 1) {      // long form: capacity | 1, size, data
        uint64_t size = 0, data = 0;
        if (!rd(at + 8, &size) || !rd(at + 16, &data) || size == 0 || size > 256 || !mem::is_mapped(data, size)) return {};
        name.assign(reinterpret_cast<const char*>(data), static_cast<size_t>(size));
    } else {           // short form: size * 2, then the characters in place
        const size_t size = b0 >> 1;
        if (size == 0 || size > 22) return {};
        name.assign(reinterpret_cast<const char*>(at + 1), size);
    }
    return clean_note(name);
}
void keep_hero_name(const std::string& slot) {
    if (!g_base || g_root.empty()) return;
    const std::string name = hero_in_memory();
    if (!g_hero_trusted) {
        if (!name.empty() && name == g_hero_at_new_game) return;   // still the playthrough before New Game's: this slot shows the default
        g_hero_trusted = true;
        NXLOG_I(kTag, "the hero's name is this playthrough's from here on (slot %s)", slot.c_str());
    }
    if (name.empty()) return;          // before the naming scene; a slot keeps a name it already has
    const stdfs::path f = dir_of(slot) / kHeroFile;
    {
        std::ifstream in(f, std::ios::binary);
        std::string line;
        if (in && std::getline(in, line) && clean_note(line) == name) return;   // unchanged
    }
    std::error_code ec;
    stdfs::create_directories(dir_of(slot), ec);
    std::ofstream out(f, std::ios::binary | std::ios::trunc);
    out << name << "\n";
    if (out) NXLOG_I(kTag, "the hero's name in slot %s: \"%s\"", slot.c_str(), name.c_str());
}

// ---- the Save prompt's box ([fefw] save_prompt_files) --------------------------------------------------------------------------------------
constexpr const char* kPromptDir = "prompt";   // not a slot name: scan() and the slot copies never see it
constexpr size_t kPlayIdAt = 0x67;              // the playthrough id in every save file's header (ReportInfo compares it): stream byte 67,
                                                // the stream starting at 0x24 after the magic and its own header
// The playthrough id the box compares with: u32 at +8 of the game-state object [0x220ab10] (written by New Game's reset, 0x719360, and by
// the full load of Auto, 0x71d100; not by Global's read, nor by the prompt's own header read). Read from main of update 131072 (Dec 6).
constexpr uint64_t kGameStateId = 8;
const auto& kGameState = g_build.saveslot.kGameState;
bool play_id_in_memory(uint32_t* out) {
    uint64_t gs = 0;
    return g_base && rd(g_base + kGameState, &gs) && gs && rd(gs + kGameStateId, out);
}
// Writes "<root>/prompt/Auto": slot `from`'s Auto with playthrough id `id`, through a temporary file renamed into place, so a reader never
// sees half a file. g_mu held. kCopyMade; kCopySameId: the file already carries `id` (no copy: the box can read it as it is); kCopyFailed:
// the file is unreadable or the copy could not be written.
enum CopyResult { kCopyFailed, kCopySameId, kCopyMade };
CopyResult prompt_copy(const std::string& from, uint32_t id) {
    auto load = [](const stdfs::path& p, std::string* out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return out->size() >= kPlayIdAt + 4 && static_cast<uint8_t>((*out)[0]) == 0xdd && static_cast<uint8_t>((*out)[1]) == 0xbc &&
               static_cast<uint8_t>((*out)[2]) == 0xef && static_cast<uint8_t>((*out)[3]) == 0xcd;
    };
    std::string data;
    if (!load(dir_of(from) / "Auto", &data)) return kCopyFailed;
    uint32_t had = 0;
    std::memcpy(&had, &data[kPlayIdAt], 4);
    if (had == id) return kCopySameId;
    std::memcpy(&data[kPlayIdAt], &id, 4);
    std::error_code ec;
    const stdfs::path dir = root_path() / kPromptDir;
    stdfs::create_directories(dir, ec);
    g_prompt_made = true;
    {
        std::ofstream f(dir / "Auto.tmp", std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
        if (!f) return kCopyFailed;
    }
    stdfs::rename(dir / "Auto.tmp", dir / "Auto", ec);
    return ec ? kCopyFailed : kCopyMade;
}
// The copy is removed once its one read is past: at the next pick, B, or the game's save. g_mu held.
void prompt_drop() {
    g_prompt_armed = false;
    if (!g_prompt_made || g_root.empty()) return;
    g_prompt_made = false;
    std::error_code ec;
    stdfs::remove_all(root_path() / kPromptDir, ec);
}

// services::SavePathHook: "/000/..." is the slot in use. Any guest thread.
bool path_hook(const std::string& host_root, std::string* path, services::SaveAccess access) {
    const bool write = access != services::SaveAccess::Read;
    std::lock_guard<std::mutex> lk(g_mu);
    static const bool log = config_get_bool("fefw", "save_log", false);   // [fefw] save_log (CONFIG_DEV.md)
    if (log) NXLOG_I(kTag, "save %s %s (slot %s in use)", write ? "write" : "read", path->c_str(), g_active.c_str());
    if (g_root.empty()) {
        g_root = host_root;
        recover_replacements();
        // Direct Continue still honors its explicit slot (including recorded routes).
        const bool picker = config_get_bool("fefw", "native_options", true) && config_get_bool("fefw", "continue_list", true);
        if (picker || !checked_save(dir_of(g_active) / "Auto")) set_active(preferred_slot(), false);
        else resume_state(g_active);
        g_had_save = has_save(g_active);
        g_prompt_made = true;      // a box copy a crashed run left behind
        prompt_drop();
        NXLOG_I(kTag, "save slots: %zu in %s, slot %s in use", scan().size(), g_root.c_str(), g_active.c_str());
    }
    // "/vNNN/...": slot NNN itself, whatever slot is in use (the Load list asks the game to show another slot's save)
    if (path->starts_with("/v") && loadable_name(path->substr(2, path->find('/', 2) - 2))) {
        if (write) return false;
        path->erase(1, 1);
        return true;
    }
    if (path->size() < 4 || path->compare(0, 4, "/000") != 0 || (path->size() > 4 && (*path)[4] != '/')) return true;
    // [fefw] save_prompt_files (on; false: the box shows the save in use, as the game does): the box above the Save list's prompt and
    // the Continue prompt (title and Load list; game::menu::ReportInfo, setup 0x16db6a0) reads "000/Auto"'s header for its picture, chapter
    // and play time, but draws nothing unless the header's playthrough id (4 bytes at kPlayIdAt, the same in every file of one playthrough)
    // matches the game's in memory (play_id_in_memory: the last Auto loaded, or New Game's). (The Continue prompt reads "vNNN/Auto" for the
    // load's header first, then "000/Auto" for the box: the slot in use.) So for 2 minutes after a pick, and only until the game writes
    // anything (a save starts with Global, then checks whether Auto exists: that check must see the slot in use), the box's read goes to a
    // copy of the picked slot's Auto carrying the id in memory (prompt_copy), when its own id differs. The copy is
    // only read: the box reads the header into its own stack, and a save is written from the game's memory. Only the first such read
    // after a pick goes there (one read per pick in Kai's Dec 3 runs), and the Continue prompt's Yes and No drop it before the game's own
    // answer runs, so no later read of Auto, such as the load after Yes, gets the copy. Kai's runs (Dec 3) showed the right box on both tabs.
    static const bool save_files = config_get_bool("fefw", "save_prompt_files", true);
    if (write && (g_prompt_armed || g_prompt_made)) prompt_drop();
    if (save_files && g_prompt_armed && !write && *path == "/000/Auto") {
        g_prompt_armed = false;
        uint32_t id = 0;
        // id 0: the game-state object is not there yet (the box then compares with 0): the box reads as the game's own does
        if (Clock::now() - g_pick_at <= std::chrono::minutes(2) && g_written_at < g_pick_at && has_save(g_box_slot) && play_id_in_memory(&id) && id) {
            const CopyResult r = prompt_copy(g_box_slot, id);
            if (r == kCopyMade) {
                if (log) NXLOG_I(kTag, "save read %s goes to slot %s's copy (the prompt's box)", path->c_str(), g_box_slot.c_str());
                *path = std::string("/") + kPromptDir + "/Auto";
                return true;
            }
            if (r == kCopySameId && g_box_slot != g_active) {      // the same playthrough as in memory: the picked slot's own file
                if (log) NXLOG_I(kTag, "save read %s goes to slot %s (the prompt's box)", path->c_str(), g_box_slot.c_str());
                *path = "/" + g_box_slot + "/Auto";
                return true;
            }
        }
    }
    if (g_delete_step == DeleteStep::Confirmed && access == services::SaveAccess::Delete && *path == "/000/Auto")
        g_delete_step = DeleteStep::Removing;
    if (g_delete_step == DeleteStep::Removing || g_delete_step == DeleteStep::Resetting) {
        // In particular the Global reset must never fork a numbered slot into Auto.
        if (*path != "/000" && *path != "/000/Global" && *path != "/000/Auto") return false;
        if (!slot_name(g_delete_slot)) return false;
        path->replace(1, 3, g_delete_slot);
        if (write) g_writes.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (write) {
        if (g_delete_step == DeleteStep::Confirmed) return false;
        if (!begin_write()) {
            NXLOG_E(kTag, "Cannot prepare save for %s. Source slot %s is unchanged", path->c_str(), g_active.c_str());
            return false;
        }
        if (*path == "/000/Auto" && access == services::SaveAccess::Write)
            g_checkpoint_written = true;
        if (path->size() > 4 && *path != "/000/Global") {
            if (g_active != kNew) g_before_new.clear();
            keep_hero_name(g_pending == kWriting ? kManual : g_staged ? kWorking : g_active);
        }
        g_cache_ok = false;
        g_written_at = Clock::now();
        g_writes.fetch_add(1, std::memory_order_relaxed);
    }
    // The game asks for its save (does it exist, open it). When the slot in use had one and has none now, Delete Save removed it: after
    // that the game goes back into its title sequence and, finding no save, starts a new game. Another slot with a save takes over, so the
    // title comes up with Continue. (A slot New Game just moved to never had a save: it stays in use.)
    if (!write && g_pending != kWriting && *path == "/000/Auto") {
        if (has_save(g_active)) g_had_save = true;
        else if (g_had_save) {
            std::error_code ec;
            stdfs::remove(dir_of(g_active) / kNoteFile, ec);   // the note goes with the save
            stdfs::remove(dir_of(g_active) / kHeroFile, ec);   // and so does the hero's name
            g_had_save = false;
            const auto next = preferred_slot();
            NXLOG_I(kTag, "slot %s was deleted: slot %s in use", g_active.c_str(), next.c_str());
            g_pending = kPendNone;
            g_before_new.clear();
            set_active(next);
        }
    }
    path->replace(1, 3, g_pending == kWriting ? kManual : g_staged ? kWorking : committed_slot());
    return true;
}

// ---- the game's entries -------------------------------------------------------------------------------------------------------------------
Kind kind_of(uint64_t item) {
    uint64_t vt = 0;
    if (!rd(item, &vt)) return kNone;
    if (vt == g_base + kVtContinue) return kContinue;
    if (vt == g_base + kVtNewGame) return kNewGame;
    if (vt == g_base + kVtDelete) return kDelete;
    for (uint64_t v : kVtSave)
        if (vt == g_base + v) return kSave;
    return kNone;
}
void redraw(::Ctx* c, uint64_t item) {
    uint64_t vt = 0, fn = 0;
    if (rd(item, &vt) && rd(vt + kSlotRedraw * 8, &fn) && fn_lookup(fn)) call(c, fn, {item});
}

// ---- the title's cursor starts on Continue ([fefw] title_continue, default on) ------------------------------------------------------------
// Without slots the game makes New Game unselectable when a save exists, so the menu's cursor starts on Continue, the first selectable
// entry. With slots New Game is selectable too (above), and the cursor started on it. The first time a title menu draws its Continue entry
// (get_text), the menu and the entry are noted; at the next frame boundary (saveslot_frame, the game thread between updates, not inside a
// draw) the cursor moves to Continue with the menu's own SetCurrent (0x1713340: (menu, item, 1, 1, 0), as the game's own callers set an
// initial entry), but only while it is still on New Game, so a player's own move is never undone. Each menu gets it once.
const auto& kSetCurrent = g_build.saveslot.kSetCurrent;
const auto& kMenuCurrent = g_build.menu.kMenuCurrent;   // BasicMenu: the current item
uint64_t g_tc_menu = 0, g_tc_item = 0;        // noted by get_text, applied by saveslot_frame (both on the game thread)
uint64_t g_tc_done_menu = 0, g_tc_done_item = 0;
int g_tc_idle = 0;                            // frames since a Continue entry was drawn: a title menu made again at the same address counts as new
bool title_continue_on() {
    static const bool on = config_get_bool("fefw", "title_continue", true);
    return on;
}
void title_continue_note(uint64_t item) {
    uint64_t menu = 0;
    g_tc_idle = 0;
    if (!rd(item + 8, &menu) || !menu || (menu == g_tc_done_menu && item == g_tc_done_item)) return;   // +8: its menu (BasicMenu::AddItem)
    g_tc_menu = menu;
    g_tc_item = item;
}
void title_continue_frame() {
    if (++g_tc_idle > 30) g_tc_done_menu = g_tc_done_item = 0;
    if (!g_tc_menu) return;
    const uint64_t menu = g_tc_menu, item = g_tc_item;
    g_tc_menu = g_tc_item = 0;
    g_tc_done_menu = menu;
    g_tc_done_item = item;
    uint64_t cur = 0;
    uint8_t selectable = 0;
    if (!rd(menu + kMenuCurrent, &cur) || kind_of(cur) != kNewGame || kind_of(item) != kContinue) return;
    if (!rd(item + 0x51, &selectable) || !selectable) return;       // Continue selectable: the Auto save exists
    ::Ctx* c = kernel::current_ctx();
    if (!c) return;
    call(c, g_base + kSetCurrent, {menu, item, 1, 1, 0});
    static int told = 0;
    if (told++ < 3) NXLOG_I(kTag, "title: the cursor starts on Continue ([fefw] title_continue)");
}

bool g_load_ok = false;              // the functions a load needs are there
bool g_delete_ok = false;
std::string g_delete_selection;  // left/right selection for the original Extras menu, independent of Continue
std::string manual_selection() {
    const auto& all = slots();
    if (slot_name(g_delete_selection) && std::find(all.begin(), all.end(), g_delete_selection) != all.end()) return g_delete_selection;
    const auto first = std::find_if(all.begin(), all.end(), slot_name);
    return first == all.end() ? std::string() : *first;
}
void delete_decidable(::Ctx* c) {
    const uint64_t item = c->x[0];
    std::lock_guard<std::mutex> lk(g_mu);
    const bool enabled = g_delete_ok && has_manual();
    // The title's visibility check (slot 6) also runs when it lays out Extras.
    // Keep the row present, but disable navigation and activation without a manual save.
    if (kind_of(item) == kDelete && mem::is_mapped(item + 0x50, 3)) {
        wr<uint8_t>(item + 0x50, enabled);
        if (!enabled) wr<uint8_t>(item + 0x52, 0);
    }
    c->x[0] = 1;
}
bool file_picker(Kind kind) {
    if (kind == kDelete) return g_delete_ok && optmenu_list_ready();
    static const bool enabled = config_get_bool("fefw", "continue_list", true);
    return kind == kContinue && enabled && g_load_ok && optmenu_list_ready();
}
// slot 2: the game's label, with the slot it stands for
static const char* const kPlain[] = {"", "Continue", "New Game", "Delete Save", "Save"};
char g_text[5][160];
void get_text(::Ctx* c) {
    const uint64_t item = c->x[0];
    const uint64_t text = call(c, g_base + kGetText, {item});
    const Kind k = kind_of(item);
    if (k == kContinue && g_tc_ok && title_continue_on()) title_continue_note(item);
    c->x[0] = text;
    if (file_picker(k)) return;
    // The game can leave New Game blank when a save exists. We enable that entry
    // even then, and it no longer gets a numbered slot suffix to supply its label.
    if (k == kNewGame) {
        if (!text || !mem::is_mapped(text, 1) || !*reinterpret_cast<const char*>(text))
            c->x[0] = reinterpret_cast<uint64_t>(kPlain[k]);
        return;
    }
    if (!text || k == kNone || !mem::is_mapped(text, 1)) return;
    const char* own = reinterpret_cast<const char*>(text);
    // The game's text is used as the start of the label only when it is plain: a message may begin with a control sequence (its bytes
    // can include zeros, which would end the copy early and leave the slot alone on the label). Then the entry's plain name stands in.
    static bool shown[5] = {};
    bool plain = own[0] != 0;
    for (size_t i = 0; plain && i < 100 && mem::is_mapped(text + i, 1) && own[i]; ++i) plain = static_cast<unsigned char>(own[i]) >= 0x20;
    if (!shown[k]) {
        shown[k] = true;
        char hex[3 * 32 + 1] = {};
        for (size_t i = 0; i < 32 && mem::is_mapped(text + i, 1); ++i) std::snprintf(hex + 3 * i, 4, "%02x ", static_cast<unsigned char>(own[i]));
        NXLOG_I(kTag, "%s: the game's label text is %s; first bytes: %s", kPlain[k], plain ? "plain" : "not plain (the plain name is used)", hex);
    }
    if (!plain) own = kPlain[k];
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_root.empty()) return;
    const size_t n = slots().size();
    char* out = g_text[k];
    static size_t told[5] = {~size_t{0}, ~size_t{0}, ~size_t{0}, ~size_t{0}, ~size_t{0}};
    if (told[k] != n) {      // once per entry and slot count: shows that the entry draws through here and what it saw
        told[k] = n;
        NXLOG_I(kTag, "%s drawn: %zu slot(s) with a save, slot %s in use", kPlain[k], n, g_active.c_str());
    }
    if (k == kDelete && has_manual()) std::snprintf(out, sizeof g_text[0], "%.100s [Slot %s]", own, manual_selection().c_str());
    else if (k == kContinue && n >= 2) std::snprintf(out, sizeof g_text[0], "%.100s [Slot %s]", own, loadable().c_str());
    else if (k == kSave && g_pending == kPendSave && Clock::now() <= g_deadline)
        std::snprintf(out, sizeof g_text[0], "%.100s [%sSlot %s]", own, has_save(g_target) ? "" : "New ", g_target.c_str());
    else return;
    c->x[0] = reinterpret_cast<uint64_t>(out);
}

// Left/right in the original menus. Delete never selects Auto or changes the active playthrough.
void step(::Ctx* c, int dir) {
    const uint64_t item = c->x[0];
    if (file_picker(kind_of(item))) {
        c->x[0] = 0;
        return;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const bool deleting = kind_of(item) == kDelete;
        auto all = scan();
        if (deleting) std::erase_if(all, auto_name);
        else all = load_files(root_path(), all, false);
        if (all.size() >= 2) {
            const auto it = std::find(all.begin(), all.end(), deleting ? manual_selection() : g_active);
            const size_t n = all.size(), at = it == all.end() ? 0 : static_cast<size_t>(it - all.begin());
            const auto& next = all[(at + n + (dir > 0 ? 1 : n - 1)) % n];
            if (deleting) g_delete_selection = next;
            else {
                g_pending = kPendNone;
                prompt_drop();
                set_active(next);
            }
            changed = true;
        }
    }
    if (changed) redraw(c, item);
    c->x[0] = changed ? 1 : 0;
}
void step_next(::Ctx* c) { step(c, 1); }
void step_prev(::Ctx* c) { step(c, -1); }

void on_saved_slot() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_hero_trusted = true;              // Continue / Delete: the name comes back from the slot's own save
    g_pending = kPendNone;
    g_load_slot.clear();
    back_to_saved();
}
bool title_prompt(::Ctx* c, uint64_t item);
bool open_files(::Ctx* c, uint64_t item, Kind kind);
void continue_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    on_saved_slot();
    if (file_picker(kContinue)) {
        c->x[0] = open_files(c, item, kContinue) ? kOpened : 1;
        return;
    }
    if (title_prompt(c, item)) return;
    c->x[0] = item;
    pass(c, g_base + kContinueA);
}
void continue_new_acall(::Ctx* c) {
    on_saved_slot();
    pass(c, g_base + kContinueNewA);
}
// Only the second Yes transfers a selection to the filesystem. No and B never
// change the active slot. The original dialog also works without native lists.
std::string g_delete_choice;  // main thread only
void delete_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    on_saved_slot();
    g_delete_choice.clear();
    if (!g_delete_ok) {
        c->x[0] = 1;
        return;
    }
    if (file_picker(kDelete)) {
        c->x[0] = open_files(c, item, kDelete) ? kOpened : 1;
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_delete_choice = manual_selection();
        if (!slot_name(g_delete_choice) || !has_save(g_delete_choice)) {
            c->x[0] = 1;
            return;
        }
    }
    pass(c, g_base + kDeleteA);
}
void delete_yes(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_delete_step != DeleteStep::None || !slot_name(g_delete_choice) || !has_save(g_delete_choice)) {
            c->x[0] = 0;
            return;
        }
        g_delete_slot = g_delete_choice;
        g_delete_choice.clear();
        g_delete_step = DeleteStep::Confirmed;
        NXLOG_I(kTag, "Delete Save: confirmed slot %s", g_delete_slot.c_str());
    }
    pass(c, g_base + g_build.saveslot.kDeleteYes);
    if (file_picker(kDelete)) {
        const uint64_t answer = c->x[0];
        optmenu_close_list(c);
        c->x[0] = answer;
    }
}
// Keep the previous Auto available until New Game commits its first complete checkpoint.
void newgame_acall(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        g_load_slot.clear();
        g_checkpoint_written = false;
        g_staged = false;
        const std::string target = kNew;
        g_hero_trusted = false;                          // the name in memory is the last playthrough's until shown otherwise
        g_hero_at_new_game = hero_in_memory();
        if (!g_root.empty()) {
            const stdfs::path src = dir_of(committed_slot()), dst = dir_of(target);
            std::error_code ec;
            stdfs::remove_all(dst, ec);
            if (ec || !stdfs::create_directories(dst, ec)) {
                NXLOG_W(kTag, "cannot prepare an empty new game folder");
                c->x[0] = 1;
                return;
            }
            if (target != g_active) {
                static const bool copy_global = config_get_bool("fefw", "new_game_global", false);
                if (copy_global && stdfs::exists(src / "Global", ec) && !stdfs::exists(dst / "Global", ec)) stdfs::copy_file(src / "Global", dst / "Global", ec);
                if (has_save(g_active)) g_before_new = g_active;
                set_active(target);
                NXLOG_I(kTag, "New Game: slot %s in use", target.c_str());
            }
            g_global_stale = true;      // a new game starts from the boot state, also in the slot already in use (after Delete Save)
        }
    }
    pass(c, g_base + kNewGameA);
}

// slot 6 of New Game: selectable with a save too (it goes to a folder of its own)
void newgame_decidable(::Ctx* c) {
    const uint64_t item = c->x[0];
    if (kind_of(item) == kNewGame && mem::is_mapped(item + 0x51, 1)) wr<uint8_t>(item + 0x51, 1);
    c->x[0] = 1;
}

// Save: a list first (ObeliskChamber_optmenu.cpp's pick list), with a Save tab and a Load tab.
//
// Save tab: New Save File and the numbered files. A on a row makes it where the next save goes and calls the game's own
// Save entry (0x188b880), whose prompt (game::menu::ReportDialog, 0x16da940(root)) comes up over the list. Yes saves there; No leaves
// everything as it was, and B on the list forgets the row.
//
// Load tab: the slots. A on a row calls what the title's Continue calls, 0x881540(root, &path, &function), with that slot's Auto file as
// the path ("vNNN/Auto", which the path hook reads as slot NNN whatever slot is in use) and the game's own function object (vtable
// 0x20c30e8, no state; its invoke makes the Continue prompt, 0x16daea0). The prompt's Yes and No are std::function objects with the
// vtables 0x20c7050 and 0x20c70d0: slot 6 of both (the invoke) points at a thunk here, so Yes first makes the slot the one in use and
// then runs the game's own Yes (0x16dd880: the pending load becomes the Auto file, 0x87e7e0(2, -1, 0); the menu ends, 0x65a7a0; the
// main sequence loads), and No only forgets the slot. The title's own Continue goes through the same two thunks with no slot set.
// When this build's prompt is not the one expected, a row loads on a second A instead, as before (load_direct).
const auto& kPendingLoad = g_build.saveslot.kPendingLoad;
const auto& kProcEnd = g_build.saveslot.kProcEnd;
const auto& kMainSeq = g_build.saveslot.kMainSeq;
const auto& kContinuePrompt = g_build.saveslot.kContinuePrompt;
const auto& kVtContinueFn = g_build.saveslot.kVtContinueFn;
const auto& kContinueFnInvoke = g_build.saveslot.kContinueFnInvoke;
const auto& kVtPromptYes = g_build.saveslot.kVtPromptYes;
const auto& kVtPromptNo = g_build.saveslot.kVtPromptNo;
const auto& kPromptYes = g_build.saveslot.kPromptYes;
// The + menu Save prompt's No, which is also its B (one function object for both: 0x878e20(root, "MID_Save_Save_Confirm", yes, no,
// cancel) gets the same one twice). It closes the report window and saves nothing.
const auto& kVtSaveNo = g_build.saveslot.kVtSaveNo;
const auto& kSaveNo = g_build.saveslot.kSaveNo;
uint64_t g_save_yes = 0;
constexpr int kFnInvoke = 6;
constexpr uint32_t kSeqLoad = 32, kPickRefused = 1, kPickDialog = 12, kPickRedraw = 13, kPickNothing = 0;
constexpr auto kLoadConfirm = std::chrono::seconds(6);
// Presentation only. Never reorder scan(): its first and last autosaves
// determine the next Continue and the checkpoint to replace.
enum class FileOrder { Default, Slot, Date };
FileOrder g_manual_order = FileOrder::Default;
bool g_history_by_slot = false;
std::vector<std::string> g_history;  // original commit order, including the latest badge
std::vector<std::string> g_rows;
int g_history_start = 0;
int g_save_rows = 0;                 // Save rows precede existing files. Title lists have no Save rows.
Kind g_files_kind = kNone;
std::string g_row_active;
bool g_show_reports = false;
uint64_t g_files_item = 0;           // the entry that owns the list
int g_load_armed = -1;               // load_direct: the Load row that was pressed once
Clock::time_point g_load_armed_at;
bool g_prompt_ok = false;            // and the game's Continue prompt can be used for it
uint64_t g_prompt_no = 0;            // the game's own "No"

bool is_load_row(int i) { return g_files_kind != kDelete && i >= g_save_rows; }
// The slot behind a row: empty for a row that is not there.
std::string row_slot(int i) {
    return i >= 0 && static_cast<size_t>(i) < g_rows.size() ? g_rows[static_cast<size_t>(i)] : std::string();
}
int row_page(int i) {
    if (!is_load_row(i)) return 0;
    return (g_save_rows ? 1 : 0) + (i >= g_history_start ? 1 : 0);
}
void row_label(int i, char* out, size_t n) {
    const std::string slot = row_slot(i);
    if (slot.empty()) {
        std::snprintf(out, n, "No free slots");
        return;
    }
    if (auto_name(slot)) {
        if (i < g_history_start) std::snprintf(out, n, "Latest Autosave");
        else std::snprintf(out, n, "%s%s", slot.c_str(), slot == g_history.front() ? " (Latest)" : "");
        return;
    }
    bool saved = true;
    if (i == 0 && g_save_rows) {
        std::lock_guard<std::mutex> lk(g_mu);
        saved = has_save(slot);
    }
    if (!saved) {
        if (g_show_reports) std::snprintf(out, n, "+   New Save File");
        else std::snprintf(out, n, "New Slot  %s", slot.c_str());
        return;
    }
    if (g_show_reports) {
        std::snprintf(out, n, "Slot: %s", slot.c_str());
        return;
    }
    std::string note;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        note = read_note(slot);
    }
    if (note.empty()) std::snprintf(out, n, "Slot %s%s", slot.c_str(), slot == g_row_active ? " (in use)" : "");
    else std::snprintf(out, n, "Slot %s%s: %s", slot.c_str(), slot == g_row_active ? "*" : "", utf8_cut(note, 28).c_str());
}
// Common_DialogSave uses ReportInfo's own header reader and formatter (the two calls in 0x16db6a0).
// The formatter takes the layout part as x1 and uses the report's layout at +0xa8 for its portrait.
// Read the chosen file directly. The prompt's current-playthrough check and temporary copy aren't needed here.
void row_report(::Ctx* c, int i, uint64_t row) {
    const auto& f = g_build.saveslot;
    const auto& opt = g_build.optmenu;
    const std::string slot = row_slot(i);
    static char part[] = "L_Report", change[] = "L_Change", note_pane[] = "T_Note";
    auto ptr = [](const void* p) { return reinterpret_cast<uint64_t>(p); };
    auto show = [&](char* pane, bool on) { call(c, g_base + f.kShowPane, {row, ptr(pane), on ? 1ull : 0ull}); };
    auto text = [&](uint64_t layout, const char* pane, const std::string& value) {
        call(c, g_base + opt.kSetText, {layout, ptr(pane), ptr(value.c_str())});
    };
    show(change, false);
    show(part, false);
    text(row, note_pane, "");
    if ((i == 0 && g_save_rows) || slot.empty()) {
        if (!slot.empty()) text(row, note_pane, "Slot " + slot);
        return;
    }
    uint64_t weak[2]{};
    const ::Ctx saved = *c;
    c->x[8] = ptr(weak);
    call(c, g_base + opt.kGetPart, {row, ptr(part)});
    *c = saved;
    const uint64_t layout = weak[0];
    if (weak[1]) call(c, g_base + opt.kReleaseWeak, {weak[1]});
    if (!layout) return;

    uint64_t report[28]{};
    report[0xa8 / 8] = layout;
    const std::string path = "v" + slot + "/Auto";
    uint64_t view[] = {ptr(path.c_str()), path.size()};
    alignas(16) uint8_t header[0x80]{};
    c->x[8] = ptr(header);
    call(c, g_base + f.kReadReport, {ptr(view)});
    *c = saved;
    if (!header[0] || (header[0x3b] & 0x40)) {
        text(row, note_pane, "Preview unavailable");
        return;
    }
    uint64_t spot = 0;
    std::memcpy(&spot, header + 0x20, 8);
    const uint64_t sp = saved.x[31] - 32;
    if (!mem::is_mapped(sp, 32)) return;
    c->x[31] = sp;
    // ReportInfo caps play time at 9999:59:59.
    uint64_t play_time = 0;
    std::memcpy(&play_time, header + 0x3c, 4);
    wr<uint64_t>(sp, (play_time & 0xffff) > 9999 ? 0x3b3b270full : play_time);
    std::memcpy(reinterpret_cast<void*>(sp + 8), header + 0x40, 8);  // timestamp
    wr<uint8_t>(sp + 16, header[0x38] & 1);
    call(c, g_base + f.kFillReport, {ptr(report), layout, header[10], header[11], header[12], spot, header[0x28], ptr(header + 0x2a)});
    *c = saved;

    // The native dialog normally takes these from live game state. Each file can be from a different playthrough.
    std::string hero, note;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        hero = slot_route_name(slot, "Ism");
        note = read_note(slot);
    }
    if (hero != "Ism") text(layout, "T_Name", hero);
    constexpr const char* difficulty[] = {"MID_Difficulty_Normal", "MID_Difficulty_Hard", "MID_Difficulty_Lunatic"};
    if (header[9] < 3) call(c, g_base + f.kSetMessage, {layout, ptr("T_Difficulty"), ptr(difficulty[header[9]])});
    if (header[8] < 2) call(c, g_base + f.kSetMessage, {layout, ptr("T_Mode"), ptr(header[8] ? "MID_Mode_Classic" : "MID_Mode_Casual")});
    if (is_load_row(i) && i == g_load_armed && Clock::now() - g_load_armed_at <= kLoadConfirm)
        text(row, note_pane, "Press A again to load");
    else if (g_notes) text(row, note_pane, "Notes: " + note);
    show(part, true);
}

void row_value(int i, char* out, size_t n) {
    const std::string slot = row_slot(i);
    if (slot.empty()) return;
    if (is_load_row(i) && i == g_load_armed && Clock::now() - g_load_armed_at <= kLoadConfirm) {
        std::snprintf(out, n, "Press A again to load");
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    if (has_save(slot)) std::snprintf(out, n, "%s", describe(slot).c_str());
    else std::snprintf(out, n, "Slot %s", slot.c_str());
}
void row_help(int i, char* out, size_t n) {
    const std::string slot = row_slot(i);
    if (slot.empty()) {
        std::snprintf(out, n, "Choose a numbered file to overwrite.");
        return;
    }
    std::string when, note;
    bool saved = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        saved = has_save(slot);
        if (saved) describe(slot, &when), note = read_note(slot);
    }
    // One line each (Kai, Dec 3): the slot's note and date, what A does, and what it costs.
    std::string at = when.empty() ? std::string() : "Saved " + when + ".";
    if (saved && g_notes && services::swkbdui::prompt_enabled()) at = (note.empty() ? std::string() : "\"" + utf8_cut(note, 40) + "\"  ") + at + "  \xEE\x83\xA3 Note";
    if (!at.empty()) at += "\n";
    if (g_files_kind == kDelete) std::snprintf(out, n, "%sDeletes this save file.", at.c_str());
    else if (is_load_row(i)) std::snprintf(out, n, "%sLoads this slot.\nProgress since your last save is lost.", at.c_str());
    else if (!saved) std::snprintf(out, n, "Saves to a new slot.\nYour existing files are kept.");
    else if (slot == g_row_active) std::snprintf(out, n, "%sOverwrites the current slot.\nIts old contents are kept in a .bak folder.", at.c_str());
    else std::snprintf(out, n, "%sSaves over this slot.\nIts old contents are kept in a .bak folder.", at.c_str());
}
// Y on a row with a save: the on-screen keyboard asks for the slot's note on its own thread (the game keeps running; the keyboard holds
// the input while it is open). OK writes it ("" removes it), cancel leaves it; the rows are drawn again.
void row_y(int i) {
    const std::string slot = row_slot(i);
    std::string initial;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (slot.empty() || !has_save(slot)) return;
        initial = read_note(slot);
    }
    if (!services::swkbdui::prompt_enabled()) {
        NXLOG_W(kTag, "note: there is no on-screen keyboard in this run; write %s/%s by hand", slot.c_str(), kNoteFile);
        return;
    }
    if (g_note_open.exchange(true)) return;
    services::swkbdui::Request r;
    r.title = "Fortune's Weave";
    r.header = "Note for slot " + slot;
    r.guide = "A name or note for this save";
    r.ok_text = "OK";
    r.initial = initial;
    r.max_len = static_cast<uint32_t>(kNoteMax);
    NXLOG_I(kTag, "note: the keyboard for slot %s", slot.c_str());
    std::thread([slot, r] {
        std::string text;
        const bool ok = services::swkbdui::ask(r, &text);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (ok) {
                write_note(slot, clean_note(text));
                g_written_at = Clock::now();      // the rows are drawn again (rows_dirty)
            } else NXLOG_I(kTag, "note: cancelled, slot %s keeps its note", slot.c_str());
        }
        g_note_open = false;
    }).detach();
}

// The rows' values are read from the files: they are drawn again for a moment after the game wrote to the save.
bool rows_dirty() {
    std::lock_guard<std::mutex> lk(g_mu);
    return Clock::now() - g_written_at < std::chrono::seconds(3);
}
// The list closes after a manual save commits, once nothing is over it and the save's writes are 0.3 s past. Once.
bool rows_close() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_close_list || Clock::now() - g_written_at < std::chrono::milliseconds(300)) return false;
    g_close_list = false;
    NXLOG_I(kTag, "Save: saved to slot %s, the list closes (it opens again with its rows as they are now)", g_active.c_str());
    return true;
}
// B on the list, or on a prompt over it: a row picked for Load is forgotten, and one picked for Save unless the game is already saving
// (a B mashed while it saves, before its first file: the save would have gone to the slot in use). A Save prompt's No / B forgets the
// pick itself (save_no).
void rows_back() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_pending == kPendSave) {
        if (g_written_at >= g_pick_at || !save_idle()) {
            NXLOG_I(kTag, "Save: B while the game saves: slot %s stays picked", g_target.c_str());
        } else {
            NXLOG_I(kTag, "Save: cancelled, slot %s is not saved to", g_target.c_str());
            g_pending = kPendNone;
        }
    }
    g_load_slot.clear();
    prompt_drop();
}

// The title or + menu's root (the process the game's prompts are made under).
uint64_t save_root() {
    uint64_t item_menu = 0, root = 0;
    if (!rd(g_files_item + 0x8, &item_menu) || !item_menu) return 0;
    return rd(item_menu + 0x98, &root) && root ? root : item_menu;
}
// The slot becomes the one in use and the game is asked to load its Auto file (what the Continue prompt's Yes does).
void load_now(::Ctx* c, const std::string& slot, uint64_t root, uint64_t seq) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        g_before_new.clear();
        set_active(slot);
        NXLOG_I(kTag, "Load: slot %s in use, asking the main sequence for a load", slot.c_str());
    }
    call(c, g_base + kPendingLoad, {2, 0xffffffffull, 0});
    call(c, g_base + kProcEnd, {root});
    wr<uint32_t>(seq + 0x98, kSeqLoad);
}
// A on a Load row without the game's prompt: once to arm it, again within a few seconds to load.
uint32_t load_direct(::Ctx* c, int i, const std::string& slot) {
    const uint64_t root = save_root();
    uint64_t seq = 0;
    if (!root) return kPickRefused;
    if (g_load_armed != i || Clock::now() - g_load_armed_at > kLoadConfirm) {
        g_load_armed = i;
        g_load_armed_at = Clock::now();
        return kPickRedraw;
    }
    g_load_armed = -1;
    if (!rd(g_base + kMainSeq, &seq) || !seq || !mem::is_mapped(seq + 0x98, 4)) return kPickRefused;
    optmenu_release_help();
    load_now(c, slot, root, seq);
    return kPickNothing;
}
// A on a Load row: the game's Continue prompt for that slot's save.
uint32_t load_pick(::Ctx* c, int i) {
    const std::string slot = row_slot(i);
    if (slot.empty() || !g_load_ok) return kPickRefused;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_close_list || !checked_save(dir_of(slot) / "Auto")) return kPickRefused;
    }
    if (!g_prompt_ok) return load_direct(c, i, slot);
    const uint64_t root = save_root();
    if (!root) return kPickRefused;
    static char path[16];                 // static: the prompt may keep the pointers past this call
    static uint64_t view[2], fn[6];
    std::snprintf(path, sizeof path, "v%s/Auto", slot.c_str());
    view[0] = reinterpret_cast<uint64_t>(path), view[1] = std::strlen(path);
    fn[0] = g_base + kVtContinueFn, fn[4] = reinterpret_cast<uint64_t>(fn);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        g_load_slot = slot;
        g_pick_at = Clock::now();
        prompt_drop();
        g_box_slot = slot;
        g_prompt_armed = slot != g_active;
        NXLOG_I(kTag, "Load: the game's Continue prompt for slot %s", slot.c_str());
    }
    call(c, g_base + kContinuePrompt, {root, reinterpret_cast<uint64_t>(view), reinterpret_cast<uint64_t>(fn)});
    return kPickDialog;
}
// A on the title's Continue: what the game's own ACall (0x16d4ae0) does, the Continue prompt for "000/Auto" (0x881540(root, &path, &fn),
// root = [item+8]'s +0x98 or [item+8] itself, the same function object, answer 12), but with the path "vNNN/Auto" (NNN the slot in use, so
// the same file) as the Load list does, so that the next "000/Auto" read is the box's and can get the copy. After left / right the slot in
// use is another playthrough than the one in memory, and the box came up empty (Kai, Dec 6). Yes and No are the game's own (no slot set:
// prompt_yes leaves the slot in use, prompt_no only drops the copy). False: not available, the game's own ACall runs.
bool title_prompt(::Ctx* c, uint64_t item) {
    static const bool save_files = config_get_bool("fefw", "save_prompt_files", true);
    if (!save_files || !g_prompt_ok || kind_of(item) != kContinue) return false;
    uint64_t item_menu = 0, root = 0;
    if (!rd(item + 0x8, &item_menu) || !item_menu) return false;
    if (!rd(item_menu + 0x98, &root) || !root) root = item_menu;
    static char path[16];                 // static: the prompt may keep the pointers past this call
    static uint64_t view[2], fn[6];
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_root.empty() || !has_save(g_active)) return false;
        std::snprintf(path, sizeof path, "v%s/Auto", g_active.c_str());
        g_pick_at = Clock::now();
        prompt_drop();
        g_box_slot = g_active;
        g_prompt_armed = true;
    }
    view[0] = reinterpret_cast<uint64_t>(path), view[1] = std::strlen(path);
    fn[0] = g_base + kVtContinueFn, fn[4] = reinterpret_cast<uint64_t>(fn);
    call(c, g_base + kContinuePrompt, {root, reinterpret_cast<uint64_t>(view), reinterpret_cast<uint64_t>(fn)});
    c->x[0] = kPickDialog;
    return true;
}
// Slot 6 of the Continue prompt's Yes: the slot the Load list asked about becomes the one in use, then the game's own Yes loads it.
void prompt_yes(::Ctx* c) {
    bool from_list = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        prompt_drop();
        if (!g_load_slot.empty() && has_save(g_load_slot)) {
            from_list = true;
            g_pending = kPendNone;
            g_before_new.clear();
            set_active(g_load_slot);
            g_hero_trusted = true;      // the name comes back from that slot's save
            NXLOG_I(kTag, "Load: yes, slot %s in use", g_load_slot.c_str());
        }
        g_load_slot.clear();
    }
    pass(c, g_base + kPromptYes);
    // On the world map the load the game just asked for waited until the slot list was closed by hand (seen on a PC): close it here.
    if (from_list) {
        const uint64_t answer = c->x[0];
        optmenu_release_help();
        optmenu_close_list(c);
        c->x[0] = answer;
    }
}
// The selection only becomes writable when the player confirms the game's manual save prompt.
void save_yes(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_pending == kPendSave) {
            g_pending = kConfirmed;
            g_deadline = Clock::now() + std::chrono::seconds(15);
        }
        prompt_drop();
    }
    pass(c, g_save_yes);
}
// No or B on the game's Save prompt: the save is cancelled, so the picked slot is forgotten. Without this the pick stayed armed (only
// B on the list itself cleared it), and an autosave or chapter save in the next half hour copied this playthrough over that slot.
void save_no(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_pending == kPendSave) NXLOG_I(kTag, "Save: no, slot %s is not saved to", g_target.c_str());
        g_pending = kPendNone;
        prompt_drop();
    }
    pass(c, g_base + kSaveNo);
}
void prompt_no(::Ctx* c) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        prompt_drop();
        if (!g_load_slot.empty()) NXLOG_I(kTag, "Load: no, slot %s stays as it is", g_load_slot.c_str());
        g_load_slot.clear();
    }
    pass(c, g_prompt_no);
}
// A on a Save row: the next save goes to that slot, and the game's own Save entry brings its prompt.
uint32_t row_pick(::Ctx* c, int i) {
    if (is_load_row(i)) return load_pick(c, i);
    const std::string slot = row_slot(i);
    if (!slot_name(slot) || !g_save_yes || !g_files_item || kind_of(g_files_item) != kSave) return kPickRefused;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_close_list) return kPickRefused;      // the rows are out of date until the list opens again
        g_load_slot.clear();
        g_target = slot;
        g_pending = kPendSave;
        g_deadline = Clock::now() + kPrompt;      // the game's prompt may stay up for a while
        g_pick_at = Clock::now();
        prompt_drop();
        g_box_slot = g_target;
        g_prompt_armed = g_target != g_active;
        NXLOG_I(kTag, "Save: slot %s picked, the game's save prompt follows", g_target.c_str());
    }
    const uint32_t answer = static_cast<uint32_t>(call(c, g_base + kSaveA, {g_files_item}));
    if (answer != kPickDialog) {      // the game did not ask (it answered something else): nothing is armed
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending = kPendNone;
        prompt_drop();
        NXLOG_I(kTag, "Save: the game's Save entry answered %u, no prompt", answer);
    }
    return answer;
}
uint32_t delete_pick(::Ctx* c, int i) {
    const auto slot = row_slot(i);
    if (!slot_name(slot) || kind_of(g_files_item) != kDelete || !g_delete_ok) return kPickRefused;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!has_save(slot) || g_delete_step != DeleteStep::None) return kPickRefused;
    }
    g_delete_choice = slot;
    NXLOG_I(kTag, "Delete Save: asking about slot %s", slot.c_str());
    const auto answer = static_cast<uint32_t>(call(c, g_base + kDeleteA, {g_files_item}));
    if (answer != kPickDialog) g_delete_choice.clear();
    return answer;
}

// Cache each header once per sort, including seconds. Missing dates sort last.
struct ManualOrder {
    bool date;
    std::map<std::string, uint64_t> stamps;
    void apply(std::vector<std::string>::iterator first, std::vector<std::string>::iterator last) {
        if (date) {
            for (auto it = first; it != last; ++it)
                if (!stamps.contains(*it)) stamps.emplace(*it, read_info(dir_of(*it) / "Auto").stamp);
        }
        std::sort(first, last, [&](const auto& a, const auto& b) {
            if (date && stamps.at(a) != stamps.at(b)) return stamps.at(a) > stamps.at(b);
            return a < b;
        });
    }
};

bool manual_by_date() {
    // With no autosave, Continue initially highlights the newest valid manual.
    return g_manual_order == FileOrder::Date ||
           (g_manual_order == FileOrder::Default && g_files_kind == kContinue && g_history.empty());
}

void order_manual_rows() {
    ManualOrder order{manual_by_date(), {}};
    auto first = g_rows.begin();
    if (g_save_rows) {
        order.apply(first + 1, first + g_save_rows);  // New Save File stays first
        first += g_save_rows;
    }
    if (g_files_kind == kDelete) order.apply(first, g_rows.end());
    else {
        if (!g_history.empty()) ++first;  // Latest Autosave stays first on Load
        order.apply(first, g_rows.begin() + g_history_start);
    }
}

void order_history() {
    auto first = g_rows.begin() + g_history_start;
    std::copy(g_history.begin(), g_history.end(), first);
    if (g_history_by_slot) std::sort(first, g_rows.end());
}

bool sorted_by_date(int row) {
    return is_load_row(row) && row >= g_history_start ? !g_history_by_slot : manual_by_date();
}

bool sort_files(int row) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_close_list || g_pending != kPendNone || g_delete_step != DeleteStep::None) return false;
    g_load_armed = -1;  // a second A must never confirm a different file
    const bool history = is_load_row(row) && row >= g_history_start;
    if (history) {
        g_history_by_slot = !g_history_by_slot;
        order_history();
    } else {
        g_manual_order = manual_by_date() ? FileOrder::Slot : FileOrder::Date;
        order_manual_rows();
    }
    const char* order = sorted_by_date(row) ? "date" : "slot";
    const char* key = history ? "autosave_sort" : "save_sort";
    std::string err;
    if (!config_write("fefw", key, order, &err))
        NXLOG_W(kTag, "Cannot remember [fefw] %s: %s", key, err.c_str());
    NXLOG_I(kTag, "%s sorted by %s", history ? "Autosaves" : "Manual saves", order);
    return true;
}

// The two title menus share the Load tab's file rows, each with its own native action.
bool open_files(::Ctx* c, uint64_t item, Kind kind) {
    uint8_t ready = 0;
    if (!rd(item + 0x52, &ready) || ready != 1) return false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_root.empty()) return false;
        g_pending = kPendNone;
        g_load_slot.clear();
        const auto files = scan();
        g_rows.clear();
        g_history.clear();
        if (kind == kDelete && !has_manual()) return false;
        if (kind == kSave) {
            g_rows.push_back(next_free());
            for (const auto& file : files)
                if (slot_name(file)) g_rows.push_back(file);
        }
        g_files_kind = kind;
        g_save_rows = static_cast<int>(g_rows.size());
        g_history_start = g_save_rows;
        if (kind == kDelete) {
            for (const auto& file : files)
                if (slot_name(file)) g_rows.push_back(file);
        } else if (kind == kContinue || g_load_ok) {
            const auto valid = load_files(root_path(), files, false);
            const auto manuals = std::find_if(valid.begin(), valid.end(), slot_name);
            if (manuals != valid.begin()) g_rows.push_back(valid.front());
            g_rows.insert(g_rows.end(), manuals, valid.end());
            g_history_start = static_cast<int>(g_rows.size());
            g_history.assign(valid.begin(), manuals);
            g_rows.insert(g_rows.end(), g_history.begin(), g_history.end());
            if (g_history_by_slot) order_history();
        }
        if (manual_by_date()) order_manual_rows();
        g_row_active = g_active;
        g_close_list = false;
    }
    OptList list;
    list.count = static_cast<int>(g_rows.size());
    if (kind == kDelete) {
        list.file_menu = OptList::FileMenu::Delete;
        list.titles[0] = "Delete Save Data";
        list.pick = delete_pick;
    } else if (kind == kContinue) {
        list.file_menu = OptList::FileMenu::Load;
        if (!list.count) return false;
        list.titles[0] = "Load";
        list.pick = load_pick;
    } else {
        list.pages = list.count > g_save_rows ? 2 : 1;
        list.titles[0] = "Save";
        if (list.pages == 2) list.titles[1] = "Load";
        list.pick = row_pick;
    }
    if (kind != kDelete && list.count > g_history_start) list.titles[list.pages++] = "Autosaves";
    list.sorted_by_date = sorted_by_date;
    list.sort = sort_files;
    list.page = row_page;
    list.label = row_label;
    list.value = row_value;
    const auto& f = g_build.saveslot;
    if (save_layout_ready() && fn_lookup(g_base + f.kSetMessage) &&
        fn_lookup(g_base + f.kReadReport) && fn_lookup(g_base + f.kFillReport) && fn_lookup(g_base + f.kShowPane))
        list.report = row_report;
    g_show_reports = list.report != nullptr;
    list.help = row_help;
    list.back = rows_back;
    list.dirty = rows_dirty;
    list.close = rows_close;
    if (g_notes && kind != kDelete) list.y = row_y;
    g_files_item = item;
    g_load_armed = -1;
    return optmenu_open_list(c, item, list);
}
void save_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    if (open_files(c, item, kSave)) {
        c->x[0] = kOpened;
        return;
    }
    c->x[0] = item;
    pass(c, g_base + kSaveA);
}

bool slot_is(uint64_t vt, int slot, uint64_t fn) {
    uint64_t v = 0;
    return rd(g_base + vt + static_cast<uint64_t>(slot) * 8, &v) && v == g_base + fn;
}
void patch(uint64_t vt, int slot, uint64_t thunk) {
    const uint64_t at = g_base + vt + static_cast<uint64_t>(slot) * 8;
    mem::protect(at & ~0xfffull, 0x1000, mem::Prot::RW);
    wr<uint64_t>(at, thunk);
}
}  // namespace

bool saveslot_dir(std::string* out) {
    // never waits: the path hook can hold the lock for a while (a save to another slot copies a whole folder under it)
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    out->clear();
    if (!g_on || g_root.empty()) return true;
    const std::u8string u = dir_of(committed_slot()).u8string();
    out->assign(u.begin(), u.end());
    return true;
}
std::string saveslot_route_name(const std::string& code) { return route_name(code); }
uint64_t saveslot_writes() { return g_writes.load(std::memory_order_relaxed); }
std::string saveslot_order_for_tests(const std::string& root, bool by_date) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto previous = g_root;
    g_root = root;
    auto files = scan();
    std::erase_if(files, auto_name);
    ManualOrder{by_date, {}}.apply(files.begin(), files.end());
    g_root = previous;
    std::string result;
    for (const auto& file : files) result += (result.empty() ? "" : ",") + file;
    return result;
}
std::string saveslot_preferred_for_tests(const std::string& root) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto previous = g_root;
    g_root = root;
    recover_replacements();
    const auto slot = preferred_slot();
    g_root = previous;
    return slot;
}
// One isolated mount per call, so tests cannot pass on in-memory staging alone.
std::string saveslot_aux_for_tests(const std::string& root, const std::string& slot, const char* name, const char* contents, bool commit) {
    if (!config_file_path().empty() || !loadable_name(slot)) return {};
    std::unique_lock<std::mutex> lk(g_mu);
    const auto root0 = g_root, active0 = g_active, state0 = g_state;
    const auto time0 = g_written_at;
    const auto writes0 = g_writes.load();
    const bool staged0 = g_staged;
    const auto before0 = g_before_new;
    g_root = root;
    g_active = slot;
    recover_replacements();
    resume_state(slot);
    lk.unlock();
    std::string path = std::string("/000/") + name;
    std::string result;
    if (path_hook(root, &path, contents ? services::SaveAccess::Write : services::SaveAccess::Read)) {
        const auto file = root_path() / path.substr(1);
        if (contents) {
            std::ofstream out(file, std::ios::binary);
            out << contents;
            out.close();
            if (after_commit(root, commit && out.good())) result = contents;
        } else {
            std::ifstream in(file, std::ios::binary);
            result.assign(std::istreambuf_iterator<char>(in), {});
        }
    }
    lk.lock();
    g_before_new = before0;
    g_root = root0, g_active = active0, g_state = state0, g_staged = staged0;
    g_written_at = time0, g_writes = writes0, g_cache_ok = false;
    return result;
}

std::string saveslot_save_to_for_tests(const std::string& root, const std::string& active, const std::string& target, bool commit, int count) {
    if (!config_file_path().empty()) return {};   // set_active writes [fefw] save_slot: never into an ini a test left loaded
    std::unique_lock<std::mutex> lk(g_mu);
    const Pending pending0 = g_pending;
    const std::string root0 = g_root, active0 = g_active, target0 = g_target, state0 = g_state;
    const Clock::time_point deadline0 = g_deadline;
    const bool close0 = g_close_list, stale0 = g_global_stale.load(), had0 = g_had_save;
    g_root = root;
    g_active = active;
    g_target = target;
    g_deadline = Clock::now() + std::chrono::minutes(1);
    const bool auto_save = target == kAuto;
    // Exercise the actual path and commit hooks, including a Global commit preceding the Auto write.
    // An unconfirmed picker must still route an automatic save to Auto.
    g_pending = auto_save ? kPendSave : kConfirmed;
    if (auto_save) g_target = active;
    const bool manual0 = g_checkpoint_written, staged0 = g_staged;
    const int count0 = g_autosave_count;
    resume_state(active);
    g_checkpoint_written = false;
    g_autosave_count = std::clamp(count, 1, kMaxAutosaves);
    const auto written0 = g_written_at;
    const uint64_t writes0 = g_writes.load();
    const std::string before0 = g_before_new;
    lk.unlock();
    std::string global = "/000/Global", file = "/000/Auto";
    const std::string prefix = std::string("/") + (auto_save ? (active == kNew ? kNew : kWorking) : kManual);
    const bool ok = path_hook(root, &global, services::SaveAccess::Write) && global == prefix + "/Global" &&
                    after_commit(root, true) && path_hook(root, &file, services::SaveAccess::Write) && file == prefix + "/Auto" &&
                    after_commit(root, commit);
    lk.lock();
    const std::string landed = ok ? g_active : std::string();
    g_before_new = before0;
    g_writes = writes0;
    g_written_at = written0;
    g_checkpoint_written = manual0;
    g_staged = staged0;
    g_state = state0;
    g_autosave_count = count0;
    g_root = root0, g_active = active0, g_target = target0, g_deadline = deadline0, g_pending = pending0;
    g_close_list = close0, g_global_stale = stale0, g_had_save = had0, g_cache_ok = false;
    return landed;
}
bool saveslot_header(const std::string& file, SaveHeader* out) {
    const SaveInfo v = read_info(stdfs::path(std::u8string(file.begin(), file.end())));
    if (!v.ok) return false;
    out->route = v.route, out->part = v.part, out->chapter = v.chapter, out->hours = v.hours, out->minutes = v.minutes;
    return true;
}

void saveslot_install(uint64_t base) {
    g_base = base;
    g_on = config_get_bool("fefw", "save_slots", true);
    if (!g_on) return;
    const std::string slot = config_get_str("fefw", "save_slot", kAuto);
    if (loadable_name(slot)) g_active = slot;
    // Until the player chooses an order, Continue can still prioritize the
    // newest manual file when no valid autosave is available.
    const auto sort = config_get_str("fefw", "save_sort", "default");
    g_manual_order = sort == "date" ? FileOrder::Date : sort == "slot" ? FileOrder::Slot : FileOrder::Default;
    g_history_by_slot = config_get_str("fefw", "autosave_sort", "date") == "slot";
    g_autosave_count = static_cast<int>(std::clamp<int64_t>(config_get_int("fefw", "autosave_count", kDefaultAutosaves), 1, kMaxAutosaves));
    if (!config_has("fefw", "autosave_count") && !config_file_path().empty()) {
        std::string err;
        if (!config_write("fefw", "autosave_count", std::to_string(kDefaultAutosaves), &err))
            NXLOG_W(kTag, "Cannot add [fefw] autosave_count to the ini: %s", err.c_str());
    }
    NXLOG_I(kTag, "Keeping %d rotating autosaves", g_autosave_count);
    g_notes = config_get_bool("fefw", "save_notes", true);
    if (config_get_bool("fefw", "native_options", true)) save_layout_install();
    services::set_save_path_hook(&path_hook, &after_commit);      // before the game mounts its save data
}

// ---- Global follows the slot ([fefw] reread_global) --------------------------------------------------------------------------------------
// The game reads its Global file (the Extra option and flags, what Continue loads) into memory once, at boot (the main sequence's first
// step, 0x664a00, the only caller of the save process's reload step 0x882940); Continue, Load, New Game and Return to Title don't read it
// again. With slots, the boot slot's Global then stayed in memory after a switch and went into the next save of another playthrough, so
// one slot's Extra settings carried into another (Kai, Dec 6: Extra settings are per slot, like a save of their own).
// After the slot in use changes to another playthrough, Global is read again from it as that reload step does: the save read (0x87f800,
// "000/Global" into GameSaveData+0x1d0; it queues to the SAVE_Worker thread and yields until the queue is empty, so it runs on main,
// never on the worker or in the path hook), then the stream begin, the Global reader and the stream end. Without a Global file the boot
// state is put back: the Extra option's default (0x9264c0, as boot and character creation do), the pending-load kind 0 and the flags
// {0, valid, 0}. Only while no save or load runs: the mount count [0x21a68e0] and the save queue's pending count are both 0 (the read
// shares GameSaveData+0x1d0 with every save). Addresses read from main of update 131072 (Dec 6).
const auto& kSaveMounts = g_build.saveslot.kSaveMounts;
const auto& kSaveTaskVar = g_build.saveslot.kSaveTaskVar;
const auto& kGameSaveData = g_build.saveslot.kGameSaveData;
const auto& kGlobalObj = g_build.saveslot.kGlobalObj;
const auto& kSaveReadFile = g_build.saveslot.kSaveReadFile;
const auto& kStreamBegin = g_build.saveslot.kStreamBegin;
const auto& kGlobalRead = g_build.saveslot.kGlobalRead;
const auto& kStreamEnd = g_build.saveslot.kStreamEnd;
const auto& kExtraDefaults = g_build.saveslot.kExtraDefaults;
constexpr uint64_t kTaskPending = 0x324, kGsdGlobalBuf = 0x1d0;
bool save_idle() {
    uint32_t mounts = 1, pending = 1;
    uint64_t o = 0, task = 0;
    return rd(g_base + kSaveMounts, &mounts) && mounts == 0 && rd(g_base + kSaveTaskVar, &o) && rd(o, &task) && rd(task + kTaskPending, &pending) &&
           pending == 0;
}
void global_frame() {
    if (!g_global_stale || !save_idle()) return;      // nothing to read, or next frame
    ::Ctx* c = kernel::current_ctx();
    uint64_t gsd = 0, obj = 0;
    if (!c || !rd(g_base + kGameSaveData, &gsd) || !gsd || !rd(g_base + kGlobalObj, &obj) || !obj || !mem::is_mapped(obj, 8)) return;
    if (!g_global_stale.exchange(false)) return;
    std::string slot;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        slot = g_active;
    }
    static char kPath[] = "000/Global";     // writable, as load_pick's path
    static uint64_t view[2];
    static uint32_t zero = 0;
    view[0] = reinterpret_cast<uint64_t>(kPath), view[1] = sizeof kPath - 1;
    const uint64_t buf = gsd + kGsdGlobalBuf;
    if (call(c, g_base + kSaveReadFile, {reinterpret_cast<uint64_t>(view), buf}) & 1) {
        zero = 0;
        call(c, g_base + kStreamBegin, {buf, reinterpret_cast<uint64_t>(&zero)});
        call(c, g_base + kGlobalRead, {buf});
        call(c, g_base + kStreamEnd, {buf, 0});
        NXLOG_I(kTag, "Global of slot %s read into the game", slot.c_str());
    } else {
        call(c, g_base + kExtraDefaults, {});
        wr<uint8_t>(gsd + 0, 0), wr<uint32_t>(gsd + 4, 0);      // +0 is a byte (the game's strb)
        wr<uint8_t>(obj + 0, 0), wr<uint8_t>(obj + 1, 1), wr<uint32_t>(obj + 4, 0);
        NXLOG_I(kTag, "slot %s has no Global: the game's Global is back to its boot state", slot.c_str());
    }
}

// Main thread, once per frame: hooks the entries once the game's data is there and is the build the addresses are for.
void saveslot_frame() {
    if (g_hooked && g_tc_ok) title_continue_frame();
    if (g_hooked) {
        std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
        if (!lk.owns_lock()) return;
        if ((g_pending == kConfirmed || g_pending == kWriting) && Clock::now() > g_deadline && save_idle()) {
            NXLOG_W(kTag, "Save request expired without a committed Auto file");
            g_pending = kPendNone;
        }
    }
    if (g_hooked && g_global_ok) global_frame();
    if (g_hooked || g_failed || !g_on || !g_base) return;
    uint64_t probe = 0;
    if (!rd(g_base + kVtContinue + kSlotACall * 8, &probe) || !probe) return;
    bool ok = slot_is(kVtContinue, kSlotACall, kContinueA) && slot_is(kVtNewGame, kSlotACall, kNewGameA) && slot_is(kVtDelete, kSlotACall, kDeleteA) &&
              slot_is(kVtContinueNew, kSlotACall, kContinueNewA) && slot_is(kVtNewGame, kSlotDecidable, kBaseDecidable);
    for (uint64_t vt : {kVtContinue, kVtDelete}) ok = ok && slot_is(vt, kSlotNext, kBaseNext) && slot_is(vt, kSlotPrev, kBasePrev);
    for (uint64_t vt : {kVtContinue, kVtNewGame, kVtDelete, kVtSave[0], kVtSave[1], kVtSave[2]}) {
        uint64_t redraw_fn = 0;
        ok = ok && slot_is(vt, kSlotText, kGetText) && rd(g_base + vt + kSlotRedraw * 8, &redraw_fn) && fn_lookup(redraw_fn);
    }
    for (uint64_t vt : kVtSave) ok = ok && slot_is(vt, kSlotACall, kSaveA);
    for (uint64_t f : {kGetText, kContinueA, kNewGameA, kDeleteA, kSaveA, kContinueNewA}) ok = ok && fn_lookup(g_base + f);
    if (!ok) {
        g_failed = true;
        NXLOG_W(kTag, "this build's title and Save entries are not the ones this was written for: the slot is [fefw] save_slot only");
        return;
    }
    const uint64_t text = hle_register("fefw.saveslot.text", get_text);
    for (uint64_t vt : {kVtContinue, kVtNewGame, kVtDelete, kVtSave[0], kVtSave[1], kVtSave[2]}) patch(vt, kSlotText, text);
    const uint64_t next = hle_register("fefw.saveslot.next", step_next), prev = hle_register("fefw.saveslot.prev", step_prev);
    for (uint64_t vt : {kVtContinue, kVtDelete}) {
        patch(vt, kSlotNext, next);
        patch(vt, kSlotPrev, prev);
    }
    patch(kVtContinue, kSlotACall, hle_register("fefw.saveslot.continue", continue_acall));
    patch(kVtNewGame, kSlotACall, hle_register("fefw.saveslot.newgame", newgame_acall));
    patch(kVtNewGame, kSlotDecidable, hle_register("fefw.saveslot.newgame_decidable", newgame_decidable));
    const auto& del = g_build.saveslot;
    g_delete_ok = slot_is(kVtDelete, kSlotDecidable, kBaseDecidable) && slot_is(del.kVtDeleteYes, kFnInvoke, del.kDeleteYes) && fn_lookup(g_base + del.kDeleteYes);
    if (g_delete_ok) {
        patch(kVtDelete, kSlotDecidable, hle_register("fefw.saveslot.delete_decidable", delete_decidable));
        patch(del.kVtDeleteYes, kFnInvoke, hle_register("fefw.saveslot.delete_yes", delete_yes));
    } else NXLOG_W(kTag, "Delete confirmation not recognized, Delete Save disabled");
    patch(kVtDelete, kSlotACall, hle_register("fefw.saveslot.delete", delete_acall));
    patch(kVtContinueNew, kSlotACall, hle_register("fefw.saveslot.continue_new", continue_new_acall));
    const uint64_t save = hle_register("fefw.saveslot.save", save_acall);
    for (uint64_t vt : kVtSave) patch(vt, kSlotACall, save);
    uint64_t seq_slot = 0;
    g_load_ok = fn_lookup(g_base + kPendingLoad) && fn_lookup(g_base + kProcEnd) && rd(g_base + kMainSeq, &seq_slot);
    if (!g_load_ok) NXLOG_W(kTag, "the functions a load needs are not where they were expected: the Save list has no Load tab");
    // the game's Continue prompt for the Load tab: its Yes and No go through here
    g_prompt_ok = g_load_ok && fn_lookup(g_base + kContinuePrompt) && slot_is(kVtContinueFn, kFnInvoke, kContinueFnInvoke) &&
                  slot_is(kVtPromptYes, kFnInvoke, kPromptYes) && rd(g_base + kVtPromptNo + kFnInvoke * 8, &g_prompt_no) && fn_lookup(g_prompt_no);
    if (g_prompt_ok) {
        patch(kVtPromptYes, kFnInvoke, hle_register("fefw.saveslot.prompt_yes", prompt_yes));
        patch(kVtPromptNo, kFnInvoke, hle_register("fefw.saveslot.prompt_no", prompt_no));
    } else if (g_load_ok) NXLOG_W(kTag, "the game's Continue prompt is not where it was expected: a Load row loads on a second A");
    // The two supported builds use the same group of std::function vtables. Check both invoke slots before patching.
    const uint64_t yes = g_build.saveslot.kVtSaveYes;
    if (slot_is(yes, kFnInvoke, g_build.saveslot.kSaveYes) && fn_lookup(g_base + g_build.saveslot.kSaveYes)) {
        g_save_yes = g_base + g_build.saveslot.kSaveYes;
        patch(yes, kFnInvoke, hle_register("fefw.saveslot.save_yes", save_yes));
    } else NXLOG_W(kTag, "Save confirmation not recognized, numbered saves disabled");
    if (slot_is(kVtSaveNo, kFnInvoke, kSaveNo) && fn_lookup(g_base + kSaveNo))
        patch(kVtSaveNo, kFnInvoke, hle_register("fefw.saveslot.save_no", save_no));
    else
        NXLOG_W(kTag, "the Save prompt's No is not where it was expected: a slot picked for Save stays picked after No until B on the list");
    g_global_ok = config_get_bool("fefw", "reread_global", true);
    for (uint64_t f : {kSaveReadFile, kStreamBegin, kGlobalRead, kStreamEnd, kExtraDefaults}) g_global_ok = g_global_ok && fn_lookup(g_base + f);
    if (!g_global_ok) NXLOG_I(kTag, "Global is not read again when the slot changes ([fefw] reread_global off, or the reader is not where expected)");
    g_tc_ok = fn_lookup(g_base + kSetCurrent);
    if (!g_tc_ok) NXLOG_W(kTag, "the menu's SetCurrent is not where it was expected: the title's cursor starts on the first entry");
    g_hooked = true;
    NXLOG_I(kTag, "save slots hooked: Continue, New Game, Delete Save and Save choose the folder ([fefw] save_slots)");
}
}  // namespace nxrt::games::ObeliskChamber
