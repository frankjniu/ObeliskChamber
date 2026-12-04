// SPDX-License-Identifier: GPL-3.0-or-later
// Handheld board detection (src/host_device.cpp). Cases from fefw-recomp #325 (metrist38).
#include "nxrt/host_device.h"
#include "test_framework.h"

NXTEST_GROUP(host_device)

NXTEST(board_detection_matches_known_handhelds) {
    // Steam Deck LCD / OLED
    CHECK(nxrt::host_board_is_handheld("Jupiter", ""));
    CHECK(nxrt::host_board_is_handheld("Galileo", "Valve"));
    CHECK(nxrt::host_board_is_handheld("  JUPITER  ", nullptr));
    // Lenovo Legion Go S (SKU product code, the model in the family)
    CHECK(nxrt::host_board_is_handheld("83N6", "Legion Go S 8APU1"));
    CHECK(nxrt::host_board_is_handheld("", "legion go s"));
    // ASUS ROG Ally / Ally X
    CHECK(nxrt::host_board_is_handheld("ROG Ally RC71L_RC71L", "ROG Ally"));
    CHECK(nxrt::host_board_is_handheld("ROG Ally X RC72LA_RC72LA", "ROG Ally"));
    CHECK(nxrt::host_board_is_handheld("", "ROG Ally"));
    // desktop and laptop boards do not match
    CHECK(!nxrt::host_board_is_handheld("System Product Name", "ASUS ROG STRIX"));
    CHECK(!nxrt::host_board_is_handheld("ROG Zephyrus G14", "ROG Zephyrus"));
    CHECK(!nxrt::host_board_is_handheld("B550-A PRO", "To be filled by O.E.M."));
    CHECK(!nxrt::host_board_is_handheld("", ""));
    CHECK(!nxrt::host_board_is_handheld(nullptr, nullptr));
}
