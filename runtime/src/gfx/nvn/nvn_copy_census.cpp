// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] copy_census = 1: which of the game's texture copies are read, and when. Measurement only, nothing is skipped or changed.
// Each copy into a texture (CopyTextureToTexture, Downsample, CopyBufferToTexture) belongs to a site: its kind, the destination's and the
// source's size and format, the destination level, and which such copy of the frame it is (the 1st, 2nd... with that signature, so a
// change in the frame's other copies does not move it). The census follows the copied region to the destination image's first use after
// the copy: sampled or bound as a storage image, the source of a copy, a render target (counted as a use: the pass may load it), an input of
// DLSS or the present, any draw indexing the texture pools while the image is registered there, or a CPU readback (nvnTextureReadTexels).
// A later copy into the same level and layer covering the region counts as overwriting it unused. The log block every 600 presents gives
// per site how many copies were first used in the same frame, the next one, later, not within the window, overwritten first; plus copies
// with the same source, destination and regions as the site's previous copy and neither image written since ("unchanged"; buffer copies
// have no source to compare: always 0). Render thread, except the readback note (a lock). Images are keyed by their GPU object, so an image
// freed and remade at the same address can blur two images; keep a window inside one scene (loads and menus change the copies).
#include "nvn_copy_census.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nvn_gpu_internal.h"

namespace nxrt::nvn::be::gpu {

bool g_copy_census = false;

namespace {

constexpr const char* kTag = "nvn.copycensus";
constexpr size_t kMaxSites = 256;
constexpr uint64_t kLogEvery = 600;

struct Site {
    int kind = 0;
    uint32_t w = 0, h = 0, sw = 0, sh = 0, level = 0, nth = 0;
    int fmt = 0, sfmt = 0;
    uint64_t n = 0, by_age[3] = {}, by_use[6] = {}, overwritten = 0, unchanged = 0, unused = 0;
    const void* last_src = nullptr;
    const void* last_dst = nullptr;
    CopyRegion last_sr{}, last_dr{};
    uint64_t last_src_gen = ~0ull, last_dst_gen_after = ~0ull;
};
struct Pending {
    uint64_t site;
    uint64_t present;
    CopyRegion r;
    const Texture* tex;
};

struct State {
    std::unordered_map<uint64_t, Site> sites;
    std::vector<uint64_t> order;                                   // sites in the order first seen (log order)
    std::unordered_map<uint64_t, uint32_t> nth;                    // signature -> copies with it this frame
    std::unordered_map<const void*, std::vector<Pending>> imgs;    // image -> copies into it not used yet
    std::unordered_set<const Texture*> pooled;                     // registered in the pools (filled once a frame, at the first pool draw)
    bool pooled_valid = false;
    uint64_t presents = 0, logged_at = 0, dropped = 0;
    std::mutex rb_mu;                                              // CPU readbacks noted by game threads, taken at the next present
    std::vector<const void*> readbacks;
};
State& st() {
    static State s;
    return s;
}
const void* key(Texture* t) { return (t && tex_gpu(t)) ? static_cast<const void*>(t->gpu) : nullptr; }
uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull; }
bool covers(const CopyRegion& a, const CopyRegion& b) {   // a covers b (same level and layer)
    return a.level == b.level && a.layer == b.layer && a.x <= b.x && a.y <= b.y && a.x + a.w >= b.x + b.w && a.y + a.h >= b.y + b.h;
}
bool same(const CopyRegion& a, const CopyRegion& b) {
    return a.level == b.level && a.layer == b.layer && a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

void use_key(State& S, const void* k, int use) {
    auto it = S.imgs.find(k);
    if (it == S.imgs.end() || it->second.empty()) return;
    for (const Pending& p : it->second) {
        auto si = S.sites.find(p.site);
        if (si == S.sites.end()) continue;
        Site& s = si->second;
        const uint64_t age = S.presents - p.present;
        s.by_age[age == 0 ? 0 : age == 1 ? 1 : 2]++;
        s.by_use[std::clamp(use, 0, 5)]++;
    }
    it->second.clear();
}

}  // namespace

bool copy_census_on() {
    static const bool on = [] {
        const bool v = nxrt::config_get_bool("nvn", "copy_census", false);
        if (v) NXLOG_I(kTag, "copy_census on: the game's texture copies are followed to their first use (a log block every %llu presents)",
                       static_cast<unsigned long long>(kLogEvery));
        g_copy_census = v;
        return v;
    }();
    return on;
}

void copy_census_copy_slow(int kind, Texture* src, Texture* dst, const CopyRegion& sr, const CopyRegion& dr) {
    const void* dk = key(dst);
    if (!dk) return;
    State& S = st();
    const void* sk = key(src);
    const VkExtent3D de = tex_image_extent(dst, 0);
    const VkExtent3D se = sk ? tex_image_extent(src, 0) : VkExtent3D{0, 0, 0};
    const int fmt = static_cast<int>(tex_vk_format(dst)), sfmt = sk ? static_cast<int>(tex_vk_format(src)) : 0;
    uint64_t sig = 0xcbf29ce484222325ull;
    for (uint64_t v : {static_cast<uint64_t>(kind), static_cast<uint64_t>(de.width), static_cast<uint64_t>(de.height), static_cast<uint64_t>(fmt),
                       static_cast<uint64_t>(se.width), static_cast<uint64_t>(se.height), static_cast<uint64_t>(sfmt), static_cast<uint64_t>(dr.level)})
        sig = mix(sig, v);
    const uint32_t nth = S.nth[sig]++;
    const uint64_t id = mix(sig, nth);
    auto si = S.sites.find(id);
    if (si == S.sites.end()) {
        if (S.sites.size() >= kMaxSites) { S.dropped++; return; }
        si = S.sites.emplace(id, Site()).first;
        S.order.push_back(id);
        Site& s = si->second;
        s.kind = kind;
        s.w = de.width;
        s.h = de.height;
        s.fmt = fmt;
        s.sw = se.width;
        s.sh = se.height;
        s.sfmt = sfmt;
        s.level = dr.level;
        s.nth = nth;
    }
    Site& s = si->second;
    s.n++;
    std::vector<Pending>& pend = S.imgs[dk];
    pend.erase(std::remove_if(pend.begin(), pend.end(),
                              [&](const Pending& p) {
                                  if (!covers(dr, p.r)) return false;
                                  auto ps = S.sites.find(p.site);
                                  if (ps != S.sites.end()) ps->second.overwritten++;
                                  return true;
                              }),
               pend.end());
    // same images and regions as this site's previous copy, neither image written since (CPU writes of the source: src clean only)
    const uint64_t sg = sk ? tex_write_gen(src) : ~0ull, dg = tex_write_gen(dst);
    if (sk && sk != dk && sk == s.last_src && dk == s.last_dst && same(sr, s.last_sr) && same(dr, s.last_dr) && sg == s.last_src_gen &&
        dg == s.last_dst_gen_after && !src->cpu_dirty.load())
        s.unchanged++;
    s.last_src = sk;
    s.last_dst = dk;
    s.last_sr = sr;
    s.last_dr = dr;
    s.last_src_gen = sg;
    s.last_dst_gen_after = dg == ~0ull ? ~0ull : dg + 1;     // tex_mark_gpu_written follows this call
    pend.push_back(Pending{id, S.presents, dr, dst});
}

void copy_census_use_slow(Texture* t, int use) {
    const void* k = key(t);
    if (k) use_key(st(), k, use);
}

void copy_census_pool_draw() {
    State& S = st();
    if (!S.pooled_valid) {
        S.pooled.clear();
        pool_registered_textures(S.pooled);
        S.pooled_valid = true;
    }
    for (auto& [k, pend] : S.imgs) {
        if (pend.empty() || !S.pooled.count(pend.back().tex)) continue;
        use_key(S, k, 4);
    }
}

void copy_census_readback(Texture* t) {   // game thread
    if (!g_copy_census || !t) return;
    State& S = st();
    std::lock_guard<std::mutex> lk(S.rb_mu);
    S.readbacks.push_back(static_cast<const void*>(t->gpu));
}

void copy_census_present() {
    if (!copy_census_on()) return;
    State& S = st();
    {
        std::lock_guard<std::mutex> lk(S.rb_mu);
        for (const void* k : S.readbacks)
            if (k) use_key(S, k, 5);
        S.readbacks.clear();
    }
    S.presents++;
    S.nth.clear();
    S.pooled_valid = false;
    if (S.presents - S.logged_at < kLogEvery) return;
    S.logged_at = S.presents;
    // copies not used yet and at least 2 presents old: counted as unused in this window and dropped
    for (auto it = S.imgs.begin(); it != S.imgs.end();) {
        auto& pend = it->second;
        pend.erase(std::remove_if(pend.begin(), pend.end(),
                                  [&](const Pending& p) {
                                      if (S.presents - p.present < 2) return false;
                                      auto si = S.sites.find(p.site);
                                      if (si != S.sites.end()) si->second.unused++;
                                      return true;
                                  }),
                   pend.end());
        it = pend.empty() ? S.imgs.erase(it) : std::next(it);
    }
    static const char* kKind[3] = {"tex", "down", "buf"};
    NXLOG_I(kTag, "copy census, last %llu presents. Site: kind, nth copy of that signature in the frame, destination WxH format level <- source WxH "
                  "format. First use: same frame / next / later / none within the window / overwritten by a copy first. Unchanged: as the "
                  "site's previous copy. By: sampled / copy src / target / dlss-present / pool draw / CPU readback%s",
            static_cast<unsigned long long>(kLogEvery), S.dropped ? " (over 256 sites: some copies not followed)" : "");
    for (uint64_t id : S.order) {
        Site& s = S.sites[id];
        if (!s.n && !s.unused && !s.overwritten) continue;
        NXLOG_I(kTag, "  %s#%u %ux%u f%d L%u <- %ux%u f%d: %llu copies; first use %llu/%llu/%llu/%llu/%llu; unchanged %llu; by %llu/%llu/%llu/%llu/%llu/%llu",
                kKind[std::clamp(s.kind, 0, 2)], s.nth, s.w, s.h, s.fmt, s.level, s.sw, s.sh, s.sfmt, static_cast<unsigned long long>(s.n),
                static_cast<unsigned long long>(s.by_age[0]), static_cast<unsigned long long>(s.by_age[1]), static_cast<unsigned long long>(s.by_age[2]),
                static_cast<unsigned long long>(s.unused), static_cast<unsigned long long>(s.overwritten), static_cast<unsigned long long>(s.unchanged),
                static_cast<unsigned long long>(s.by_use[0]), static_cast<unsigned long long>(s.by_use[1]), static_cast<unsigned long long>(s.by_use[2]),
                static_cast<unsigned long long>(s.by_use[3]), static_cast<unsigned long long>(s.by_use[4]), static_cast<unsigned long long>(s.by_use[5]));
        s.n = s.unchanged = s.unused = s.overwritten = 0;
        std::fill(std::begin(s.by_age), std::end(s.by_age), 0);
        std::fill(std::begin(s.by_use), std::end(s.by_use), 0);
    }
    S.dropped = 0;
}

}  // namespace nxrt::nvn::be::gpu
