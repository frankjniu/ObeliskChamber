// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] copy_census = 1: which of the game's texture copies are read, and when. Measurement only, nothing is skipped or changed.
// Each copy into a texture (CopyTextureToTexture, Downsample, CopyBufferToTexture) is a site: its kind and its place among the frame's
// copies. The census follows the destination image to the first use after the copy: sampled or bound as a storage image, the source of a
// copy, a render target (counted as a read: the pass may load it), or an input of DLSS or the present. The log line every 600 presents
// gives per site how many copies were first used in the same frame, the next one, later, never (within the window), and how many were
// overwritten by another copy first; plus copies whose source and destination had not been written since the site's previous copy.
// Render thread only. Images are keyed by their GPU object, so an image freed and remade at the same address can blur two images.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nvn_gpu_internal.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "nvn.copycensus";
constexpr int kSites = 64;        // copies a frame followed (the game makes ~24 at 4K)
constexpr uint64_t kLogEvery = 600;

struct Site {
    int kind = 0;
    uint32_t w = 0, h = 0, sw = 0, sh = 0;
    int fmt = 0;
    uint64_t n = 0, by_age[3] = {}, by_use[4] = {}, overwritten = 0, unchanged = 0;
    const void* last_src = nullptr;
    uint64_t last_src_gen = ~0ull, last_dst_gen_after = ~0ull;
    const void* last_dst = nullptr;
};
struct Img {
    int site = -1;
    uint64_t present = 0;
    bool used = true;
};

struct State {
    Site sites[3][kSites];
    std::unordered_map<const void*, Img> imgs;
    uint64_t presents = 0, logged_at = 0, frame_copies = 0, beyond = 0;
};
State& st() {
    static State s;
    return s;
}
const void* key(Texture* t) { return (t && tex_gpu(t)) ? static_cast<const void*>(t->gpu) : nullptr; }

}  // namespace

bool copy_census_on() {
    static const bool on = [] {
        const bool v = nxrt::config_get_bool("nvn", "copy_census", false);
        if (v) NXLOG_I(kTag, "copy_census on: the game's texture copies are followed to their first use (a log line every %llu presents)",
                       static_cast<unsigned long long>(kLogEvery));
        return v;
    }();
    return on;
}

// kind: 0 CopyTextureToTexture, 1 Downsample, 2 CopyBufferToTexture. Called before the destination is marked written.
void copy_census_copy(int kind, Texture* src, Texture* dst) {
    if (!copy_census_on()) return;
    const void* dk = key(dst);
    if (!dk) return;
    State& S = st();
    const uint64_t ord = S.frame_copies++;
    if (ord >= kSites) { S.beyond++; return; }
    Site& s = S.sites[kind][ord];
    const VkExtent3D de = tex_image_extent(dst, 0);
    s.kind = kind;
    s.w = de.width;
    s.h = de.height;
    s.fmt = static_cast<int>(tex_vk_format(dst));
    const void* sk = key(src);
    if (sk) {
        const VkExtent3D se = tex_image_extent(src, 0);
        s.sw = se.width;
        s.sh = se.height;
    }
    s.n++;
    Img& im = S.imgs[dk];
    if (!im.used && im.site >= 0) {
        const int k = im.site / kSites, o = im.site % kSites;
        S.sites[k][o].overwritten++;
    }
    // the same source and destination as this site's previous copy, neither written since (CPU uploads of the source not seen: src clean only)
    const uint64_t sg = sk ? tex_write_gen(src) : ~0ull, dg = tex_write_gen(dst);
    if (sk && sk == s.last_src && dk == s.last_dst && sg == s.last_src_gen && dg == s.last_dst_gen_after && !src->cpu_dirty.load()) s.unchanged++;
    s.last_src = sk;
    s.last_dst = dk;
    s.last_src_gen = sg;
    s.last_dst_gen_after = dg == ~0ull ? ~0ull : dg + 1;     // tex_mark_gpu_written follows this call
    im.site = kind * kSites + static_cast<int>(ord);
    im.present = S.presents;
    im.used = false;
}

// use: 0 sampled or storage image, 1 copy source, 2 render target, 3 DLSS input or present
void copy_census_use(Texture* t, int use) {
    if (!copy_census_on()) return;
    const void* k = key(t);
    if (!k) return;
    State& S = st();
    auto it = S.imgs.find(k);
    if (it == S.imgs.end() || it->second.used) return;
    Img& im = it->second;
    im.used = true;
    if (im.site < 0) return;
    Site& s = S.sites[im.site / kSites][im.site % kSites];
    const uint64_t age = S.presents - im.present;
    s.by_age[age == 0 ? 0 : age == 1 ? 1 : 2]++;
    s.by_use[std::clamp(use, 0, 3)]++;
}

void copy_census_present() {
    if (!copy_census_on()) return;
    State& S = st();
    S.presents++;
    S.frame_copies = 0;
    if (S.presents - S.logged_at < kLogEvery) return;
    S.logged_at = S.presents;
    // copies not used yet and at least 2 presents old: counted as unused for this window (and left out of the next one)
    uint64_t unused[3][kSites] = {};
    for (auto& [k, im] : S.imgs) {
        if (im.used || im.site < 0 || S.presents - im.present < 2) continue;
        unused[im.site / kSites][im.site % kSites]++;
        im.used = true;
    }
    static const char* kKind[3] = {"tex", "down", "buf"};
    NXLOG_I(kTag, "copy census, last %llu presents (site = kind#place in the frame; first use: same frame / next / later / not within the window; "
                  "overwritten by a copy first; src+dst unchanged since the site's previous copy; first use as sampled/copy src/target/dlss-present)%s",
            static_cast<unsigned long long>(kLogEvery), S.beyond ? " (more than 64 copies in some frames: the rest not followed)" : "");
    for (int kd = 0; kd < 3; ++kd)
        for (int o = 0; o < kSites; ++o) {
            Site& s = S.sites[kd][o];
            if (!s.n) continue;
            NXLOG_I(kTag, "  %s#%d %ux%u fmt %d from %ux%u: %llu copies; first use %llu/%llu/%llu/%llu; overwritten %llu; unchanged %llu; use %llu/%llu/%llu/%llu",
                    kKind[kd], o, s.w, s.h, s.fmt, s.sw, s.sh, static_cast<unsigned long long>(s.n), static_cast<unsigned long long>(s.by_age[0]),
                    static_cast<unsigned long long>(s.by_age[1]), static_cast<unsigned long long>(s.by_age[2]), static_cast<unsigned long long>(unused[kd][o]),
                    static_cast<unsigned long long>(s.overwritten), static_cast<unsigned long long>(s.unchanged), static_cast<unsigned long long>(s.by_use[0]),
                    static_cast<unsigned long long>(s.by_use[1]), static_cast<unsigned long long>(s.by_use[2]), static_cast<unsigned long long>(s.by_use[3]));
            const Site keep = s;
            s = Site();
            s.last_src = keep.last_src;
            s.last_dst = keep.last_dst;
            s.last_src_gen = keep.last_src_gen;
            s.last_dst_gen_after = keep.last_dst_gen_after;
        }
    S.beyond = 0;
}

}  // namespace nxrt::nvn::be::gpu
