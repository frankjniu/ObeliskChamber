// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] copy_census (nvn_copy_census.cpp, measurement only): hooks at the game's copies into textures, at the first uses of a texture, and
// at presents. Off, each hook is one load of g_copy_census inline (set at the first present when the switch is on).
#pragma once
#include <cstdint>

namespace nxrt::nvn::be {
struct Texture;
namespace gpu {

struct CopyRegion {
    uint32_t level = 0, layer = 0;
    int32_t x = 0, y = 0, w = 0, h = 0;
};

extern bool g_copy_census;
bool copy_census_on();
void copy_census_copy_slow(int kind, Texture* src, Texture* dst, const CopyRegion& sr, const CopyRegion& dr);
void copy_census_use_slow(Texture* t, int use);
void copy_census_pool_draw();
void copy_census_readback(Texture* t);   // game thread (nvnTextureReadTexels)
void copy_census_present();              // render thread, every present (reads the switch)

// kind: 0 CopyTextureToTexture, 1 Downsample, 2 CopyBufferToTexture (src null). Before the destination is marked written.
inline void copy_census_copy(int kind, Texture* src, Texture* dst, const CopyRegion& sr, const CopyRegion& dr) {
    if (g_copy_census) copy_census_copy_slow(kind, src, dst, sr, dr);
}
// use: 0 sampled or storage image, 1 copy source, 2 render target, 3 DLSS input or present
inline void copy_census_use(Texture* t, int use) {
    if (g_copy_census) copy_census_use_slow(t, use);
}
inline void copy_census_pool_use() {     // a draw or dispatch indexing the texture pools
    if (g_copy_census) copy_census_pool_draw();
}

}  // namespace gpu
}  // namespace nxrt::nvn::be
