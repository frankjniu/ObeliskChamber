// SPDX-License-Identifier: GPL-3.0-or-later
// Whose depth and motion frame generation gets (src/gfx/extras/framegen_choice.h), frame by frame.
#include "../src/gfx/extras/framegen_choice.h"
#include "../src/gfx/nvn/nvn_proven.h"

#include "test_framework.h"
NXTEST_GROUP(framegen_choice)

namespace {
using nxrt::extras::FgRetired;
}  // namespace

// A submission fails and the render thread signals the timeline for it.
NXTEST(proven_completion) {
    nxrt::nvn::be::ProvenDone p;
    CHECK_EQ(p.done(0), 0ull);
    CHECK_EQ(p.done(7), 7ull);
    p.failed(10);                                     // 8 and 9 may still run
    CHECK_EQ(p.done(10), 7ull);
    p.failed(11);
    CHECK_EQ(p.done(11), 7ull);
    CHECK_EQ(p.done(12), 12ull);                      // a later one finished, and all before it with it
    CHECK_EQ(p.done(12), 12ull);
    FgRetired image;                                  // retired while 9 was the last
    nxrt::nvn::be::ProvenDone q;
    q.done(7);
    q.failed(10);
    for (uint32_t i = 0; i < 20; ++i) CHECK(!image.present(true, 9 + i, q.done(10)));
    CHECK(image.present(true, 30, q.done(12)));
}
