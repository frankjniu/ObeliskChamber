// SPDX-License-Identifier: GPL-3.0-or-later
// The gameplay rate is changed while the game runs, and nothing else: the frame limit follows it at the next frame, up and down again, and the
// player's own limit stays as it was saved. Play mode as it runs in the game, without a window.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "ObeliskChamber_game.h"
#include "nxrt/config.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/game.h"
#include "nxrt/hooks.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "play/play_game.h"
#include "play/play_ui.h"
#include "test_framework.h"
#include "test_platform.h"

NXTEST_GROUP(fefw_frame_cap)

namespace nxrt::games::ObeliskChamber {
std::string option_for_tests(const char* label, int step = 0, const char** help = nullptr);
}

namespace {
using namespace nxrt;
namespace stdfs = std::filesystem;
constexpr uint64_t kBase = 0x5B00000000ull;
constexpr double kHz = 100;                 // the display's

void frame() {
    ::Ctx c{};
    nx_hook_entry(&c, kBase + game::info().play->frame_update);
}
double cap_now() { return play::limiter()->target_fps(); }

std::string text_of(const stdfs::path& p) {
    std::ifstream in(p);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
}  // namespace

NXTEST(the_frame_limit_follows_the_gameplay_rate) {
    for (const char* set : {"NXRT_FEFW_FPS60", "NXRT_FEFW_FPS120", "NXRT_FEFW_FPS240", "NXRT_LATENCY_VSYNC_CAP"}) nxtest::set_env(set, "");   // the file below counts
    const auto dir = stdfs::temp_directory_path() / ("nxrt_frame_cap_" + std::to_string(nxtest::process_id()));
    stdfs::create_directories(dir);
    const auto controls = dir / "controls.ini", ini = dir / "game.ini";
    std::ofstream(ini) << "[play]\ncontrols = " << controls.string() << "\ngame_base = 0x5B00000000\n[fefw]\nfps60 = 0\nfps120 = 0\n";
    REQUIRE(config_load_file(ini.string().c_str()));
    nxtest::set_env("NXRT_FORCE_REFRESH_HZ", "100");
    REQUIRE(platform::init());
    play::load();
    play::StartOptions o;
    o.overlay = false;
    REQUIRE(play::start(o));

    const double vsync = kHz * 0.9995;
    struct Row { bool vsync; int limit; double at30, at60, at120; };
    const Row rows[] = {
        {false, 60, 60, 60, 120},    {false, 30, 30, 60, 120}, {false, 240, 240, 240, 240}, {false, 0, 0, 0, 0},
        {false, -1, kHz, kHz, kHz},  {true, 60, 60, 60, vsync}, {true, 30, 30, 60, vsync},  {true, -1, vsync, vsync, vsync}, {true, 0, 0, 0, 0},
    };
    for (const Row& row : rows) {
        auto s = play::ui_host()->settings();
        s.display.vsync = row.vsync;
        s.display.fps_cap = row.limit;
        play::ui_host()->apply(s);
        frame();
        if (!stdfs::exists(controls)) return nxtest::skip("play mode was started by another group in this process, with its own settings");
        const auto now = [&](double want) {
            frame();
            CHECK_MSG(cap_now() == want, (std::string(row.vsync ? "vsync, " : "") + "limit " + std::to_string(row.limit) + ": " + std::to_string(cap_now()) +
                                          " instead of " + std::to_string(want)).c_str());
        };
        now(row.at30);
        const std::string saved = text_of(controls);
        // As the F1 menu does it.
        for (const int rate : {120, 30, 60, 120, 60, 30}) {
            games::ObeliskChamber::play_set_rate(rate);
            now(rate == 120 ? row.at120 : rate == 60 ? row.at60 : row.at30);
        }
        // The in-game options: 30, 60, 120 and back.
        const char* const kRow = "Gameplay Frame Rate";
        CHECK_EQ(games::ObeliskChamber::option_for_tests(kRow, 1), "60 fps");
        now(row.at60);
        CHECK_EQ(games::ObeliskChamber::option_for_tests(kRow, 1), "120 fps");
        now(row.at120);
        CHECK_EQ(games::ObeliskChamber::option_for_tests(kRow, -1), "60 fps");
        now(row.at60);
        CHECK_EQ(games::ObeliskChamber::option_for_tests(kRow, -1), "30 fps");
        now(row.at30);
        CHECK_EQ(play::ui_host()->settings().display.fps_cap, row.limit);
        CHECK(!saved.empty() && text_of(controls) == saved);
    }
    play::stop();
    config_clear();
    std::error_code ec;
    stdfs::remove_all(dir, ec);
}
