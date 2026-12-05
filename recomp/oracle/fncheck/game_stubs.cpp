// SPDX-License-Identifier: GPL-3.0-or-later
// fncheck_runner only (-DFNC_MODULE_LIB): definitions a game's lifted main expects from the game exe, as in
// recomp/games/fefw/link_check.cpp. No flat function table, so every guest call goes through call_indirect (runner.cpp), and
// each nx_hle_* body (game-build/fefw/src/fefw_hle.cpp) runs the original lifted code, which is what Unicorn runs too.
#include <nxrecomp/ctx.h>

extern "C" {
uint32_t *nx_fn_flat = nullptr;
uint64_t nx_fn_flat_n = 0;
uintptr_t nx_fn_flat_host = 0;
void nx_hle_zstd_multiframe(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
void nx_hle_cull_view_box(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
void nx_hle_cull_cylinder_box(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
void nx_hle_sa_allocate_aligned(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
void nx_hle_sa_free(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
void nx_hle_sa_reallocate(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
void nx_hle_sa_get_size_of(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
}
