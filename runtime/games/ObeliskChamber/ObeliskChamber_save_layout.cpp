// SPDX-License-Identifier: GPL-3.0-or-later
// Fortune's Weave: native Save / Load layouts. Build two additional layouts from the mounted CommonMenu archive.
// Only the save picker requests them. The original Settings, dialogs and mod menus use their unchanged layouts.
#include "ObeliskChamber_game.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <zstd.h>

#include "nxrt/log.h"
#include "nxrt/mod_api.h"
#include "nxrt/services_api.h"

namespace nxrt::games::ObeliskChamber {
namespace {
using Bytes = std::vector<uint8_t>;
std::atomic<bool> ready{false};
constexpr const char* tag = "fefw.saveslot";

template<class T> T get(const Bytes& bytes, size_t pos) {
    T v{};
    std::memcpy(&v, bytes.data() + pos, sizeof v);
    return v;
}
template<class T> void put(Bytes& bytes, size_t pos, T value) {
    std::memcpy(bytes.data() + pos, &value, sizeof value);
}
bool matches(const Bytes& bytes, size_t pos, const char* text) {
    return pos <= bytes.size() && std::strlen(text) <= bytes.size() - pos &&
           std::memcmp(bytes.data() + pos, text, std::strlen(text)) == 0;
}

// Common_Setting and its item are identical in 131072 and 1.2.0. Keep the native alignment pane, scrolling,
// selection animations, text, key help and tabs. Three visible rows and a fourth for the scroll animation replace fourteen visible rows and a spare.
bool layouts(Bytes& menu, Bytes& item) {
    if (menu.size() != 0x1f74 || item.size() != 0x76c || !matches(menu, 0, "FLYT") || !matches(item, 0, "FLYT") ||
        !matches(menu, 0x30, "Common_Setting") || !matches(menu, 0x1b6c, "L_Cursor") ||
        !matches(menu, 0xa90, "Viewport") || !matches(menu, 0x1970, "L_ScrollBar") || !matches(menu, 0x1bec, "N_Info") ||
        !matches(item, 0x3b8, "Frm") || !matches(item, 0x464, "T_Txt") ||
        !matches(item, 0x540, "L_Change") || !matches(item, 0x5e8, "Overlay")) return false;
    using namespace save_layout;
    // A plain ui2d parts pane, with the same transform conventions as L_Cursor.
    Bytes part(menu.begin() + 0x1b60, menu.begin() + 0x1bd8);
    std::memset(part.data() + 12, 0, 24);
    std::memcpy(part.data() + 12, "L_Report", 9);
    std::memset(part.data() + 96, 0, 24);
    std::memcpy(part.data() + 96, "Common_DialogSave", 18);
    put(part, 44, width / 2);
    put(part, 48, report_y);      // N_SaveDateBody is 230 above the origin
    put(part, 68, scale);
    put(part, 72, scale);
    put(part, 76, native_width);
    put(part, 80, native_height);

    // Use the former help area for the file list. Wdw is top anchored and clips its children.
    constexpr float window = width + 90.f, edge = width / 2 + 13.f;
    put(menu, 0x9a0 + 76, window);
    put(menu, 0x9a0 + 80, viewport + 64.f);
    put(menu, 0xa84 + 76, window);
    put(menu, 0xa84 + 80, viewport);  // Viewport
    put(menu, 0xb14 + 44, -width / 2);  // MenuItemTemp
    put(menu, 0xc40, width);  // L_MenuItem_Info frame override
    put(menu, 0xc54 + 44, -width / 2);  // MenuItemList
    put(menu, 0x1964 + 44, edge);  // L_ScrollBar
    put(menu, 0x1b54, window);  // L_PageTab frame override
    put(menu, 0x1b60 + 44, -edge);  // L_Cursor
    menu[0x1be0 + 8] &= ~1;  // N_Info
    put(menu, 0x1964 + 204, viewport);  // scroll bar's Frm height override
    for (int i = 0; i < 15; ++i) {
        const size_t at = 0xcf0 + 0xd4 * i;
        if (!matches(menu, at, "prt1") || !matches(menu, at + 136, "Common_Setting_MenuItem") ||
            !matches(menu, at + 160, "usd1")) return false;
        std::memcpy(menu.data() + at + 136, "Common_Reports_MenuItem", 23);
        put(menu, at + 48, -(height + gap) * i);
        put(menu, at + 80, height);
    }
    menu.erase(menu.begin() + 0xcf0 + parts * 0xd4, menu.begin() + 0xcf0 + 15 * 0xd4);
    put<uint16_t>(menu, 16, get<uint16_t>(menu, 16) - 2 * (15 - parts));
    put(menu, 0xc54 + 48, -height / 2);
    put(menu, 0xc54 + 80, height);

    put(item, 0x3ac + 76, width);
    put(item, 0x3ac + 80, height);
    put(item, 0x5dc + 76, width);
    put(item, 0x5dc + 80, height);
    item[0x534 + 10] = 0;   // keep the native value binding, without its option arrows
    put(item, 0x458 + 44, text_x);
    put(item, 0x458 + 48, label_y);
    put(item, 0x458 + 76, 285.f);
    Bytes note(item.begin() + 0x458, item.begin() + 0x534);
    std::memcpy(note.data() + 12, "T_Note", 7);
    put(note, 48, note_y);
    put(note, 76, 416.f);
    item.insert(item.begin() + 0x534, note.begin(), note.end());
    item.insert(item.begin() + 0x458, part.begin(), part.end());
    put<uint16_t>(item, 16, get<uint16_t>(item, 16) + 3);
    for (auto* layout : {&menu, &item}) {
        put<uint32_t>(*layout, 12, static_cast<uint32_t>(layout->size()));
        if (matches(*layout, 0x30, "Common_Setting")) std::memcpy(layout->data() + 0x30, "Common_Reports", 14);
    }
    return true;
}

// Add copies to the SARC index and append their data. Keep offsets and alignment of every original resource intact.
bool add_layouts(Bytes& arc) {
    if (arc.size() < 40 || !matches(arc, 0, "SARC") || !matches(arc, 20, "SFAT") || get<uint16_t>(arc, 6) != 0xfeff) return false;
    const size_t count = get<uint16_t>(arc, 26), table = 32 + count * 16, names = table + 8, data = get<uint32_t>(arc, 12);
    if (names > data || data > arc.size() || !matches(arc, table, "SFNT") || get<uint32_t>(arc, 28) != 101) return false;
    struct Node { uint32_t hash, name, start, end; };
    static_assert(sizeof(Node) == 16);
    std::vector<Node> nodes;
    std::vector<std::pair<std::string, Bytes>> copies;
    size_t name_size = 0;
    bool has_report = false;
    for (size_t i = 0; i < count; ++i) {
        const Node n = get<Node>(arc, 32 + i * 16);
        nodes.push_back(n);
        const size_t off = (n.name & 0xffffff) * 4;
        if (!(n.name >> 24) || names + off >= data || n.start > n.end || n.end > arc.size() - data) return false;
        const auto* str = reinterpret_cast<const char*>(arc.data() + names + off);
        const auto* end = static_cast<const char*>(std::memchr(str, 0, data - names - off));
        if (!end) return false;
        std::string key(str, end);
        name_size = std::max(name_size, off + ((key.size() + 4) & ~size_t{3}));
        if (key == "blyt/Common_DialogSave.bflyt") has_report = n.end - n.start == 0x2a90;
        if (key == "blyt/Common_Setting.bflyt" || key == "blyt/Common_Setting_MenuItem.bflyt" ||
            key.starts_with("anim/Common_Setting_MenuItem_")) {
            key.replace(5, 14, "Common_Reports");
            copies.emplace_back(key, Bytes(arc.begin() + data + n.start, arc.begin() + data + n.end));
        }
    }
    if (!has_report || copies.size() != 6 || count + copies.size() > 65535) return false;
    std::sort(copies.begin(), copies.end());
    if (copies[4].first != "blyt/Common_Reports.bflyt" || copies[5].first != "blyt/Common_Reports_MenuItem.bflyt" ||
        !layouts(copies[4].second, copies[5].second)) return false;
    const size_t extra = copies.size() * 16;
    if (names + extra + name_size > data) return false;
    std::memmove(arc.data() + table + extra, arc.data() + table, 8 + name_size);
    for (const auto& [name, bytes] : copies) {
        const size_t at = names + extra + name_size;
        if (at + name.size() + 1 > data) return false;
        std::memcpy(arc.data() + at, name.c_str(), name.size() + 1);
        uint32_t hash = 0;
        for (unsigned char ch : name) hash = hash * 101 + ch;
        arc.resize((arc.size() + 15) & ~size_t{15});
        const auto start = static_cast<uint32_t>(arc.size() - data);
        nodes.push_back({hash, 0x1000000u | static_cast<uint32_t>(name_size / 4), start, start + static_cast<uint32_t>(bytes.size())});
        arc.insert(arc.end(), bytes.begin(), bytes.end());
        name_size += (name.size() + 4) & ~size_t{3};
    }
    std::sort(nodes.begin(), nodes.end(), [](Node a, Node b) { return a.hash < b.hash; });
    std::memcpy(arc.data() + 32, nodes.data(), nodes.size() * 16);
    put<uint32_t>(arc, 8, static_cast<uint32_t>(arc.size()));
    put<uint16_t>(arc, 26, static_cast<uint16_t>(nodes.size()));
    return true;
}

bool match(const std::string& key) { return key == "/layout/commonmenu.arc.zst"; }
void edit(const NxModFile* file, void*) {
    const auto size = ZSTD_getFrameContentSize(file->data, file->size);
    if (size > (96ull << 20)) return;
    Bytes arc(size);
    if (ZSTD_decompress(arc.data(), arc.size(), file->data, file->size) != size || !add_layouts(arc)) {
        NXLOG_W(tag, "CommonMenu layout not recognized, using the original slot rows");
        return;
    }
    Bytes out(ZSTD_compressBound(arc.size()));
    const auto n = ZSTD_compress(out.data(), out.size(), arc.data(), arc.size(), 1);
    if (ZSTD_isError(n)) return;
    file->replace(file, out.data(), n);
    ready = true;
    NXLOG_I(tag, "Native save file layouts added to CommonMenu");
}
}  // namespace

void save_layout_install() { services::modapi::add_runtime_edit("save files", &match, &edit, nullptr); }
bool save_layout_ready() { return ready.load(); }
}  // namespace nxrt::games::ObeliskChamber
