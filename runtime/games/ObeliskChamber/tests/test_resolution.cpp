// SPDX-License-Identifier: GPL-3.0-or-later
// The sizes reported by the graphics menu, and how the menus hand a change of them to the game's thread.

#include "ObeliskChamber_game.h"
#include "nxrt/config.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_resolution)
using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;

NXTEST(fixed_size_and_pool_limit) {
    config_load_string("[fefw]\noutput=3440x1440\nrender=1920x1080\nrender_ratio=0.67\n");
    auto p = res_preview(true);
    CHECK(p.render_w == 1920 && p.render_h == 1080 && !p.capped);
    p = res_preview(false);
    CHECK(p.render_w == 1720 && p.render_h == 720 && p.capped);
    config_set("fefw", "render", "");
    p = res_preview(true);
    CHECK(p.render_w == 2294 && p.render_h == 960);
    config_set("fefw", "output", "1080p");
    config_set("fefw", "render", "3000x2000");
    p = res_preview(true);
    CHECK(p.render_w == 1920 && p.render_h == 1080);
    config_set("fefw", "output", "console");
    config_set("fefw", "render", "1024x768");
    p = res_preview(true);
    CHECK(!p.output_w && p.render_w == 1024 && p.render_h == 768);
}

NXTEST(menu_edits_apply_together_on_the_next_frame) {
    ResolutionChanges changes;
    CHECK(changes.take_edit() == ResolutionChanges::None && changes.take_toggle() == -1);
    changes.request(true);
    changes.toggle(true);
    changes.request(false);
    changes.toggle(false);
    CHECK(changes.take_edit() == ResolutionChanges::Force);
    CHECK(changes.take_toggle() == 0);
    CHECK(changes.take_edit() == ResolutionChanges::None && changes.take_toggle() == -1);
    changes.request(false);
    changes.toggle(true);
    CHECK(changes.take_edit() == ResolutionChanges::Size && changes.take_toggle() == 1);
}

NXTEST(rebuild_requests_wait_for_the_main_thread) {
    DynamicScale scale;
    CHECK(!scale.begin_frame());
    scale.request(0.9f);
    CHECK(scale.current() == 1.0f);
    CHECK(scale.begin_frame() && scale.current() == 0.9f);
    CHECK(!scale.begin_frame());
    scale.request(0.8f);
    scale.request(1.0f);   // paused or switched off before the next frame
    CHECK(scale.current() == 0.9f);
    CHECK(scale.begin_frame() && scale.current() == 1.0f);
    CHECK(!scale.begin_frame());
}
