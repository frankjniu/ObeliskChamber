// SPDX-License-Identifier: GPL-3.0-or-later
// The game's two histories of the visible area and its enlargement before projection.
#pragma once
#include <algorithm>
#include <cmath>
#include "nxrt/own_sight.h"
#include "nxrt/own_takeover.h"

namespace nxrt::own {
// Render thread. A field read or even drawn can still lose its turn to the game, or its submission can fail.
// Only a whole picture accepted at present counts. A menu, split, lost frame or load breaks the run.
class CoveredFrames {
    std::shared_ptr<SightBattle> battle_;
    uint64_t owner_ = 0, view_ = 0;
    uint32_t last_ = 0, count_ = 0, required_ = 0;
    bool needed_ = false, blocked_ = false, lost_ = false;

    bool follows(const Sight& s, uint64_t view) const {
        return count_ && s.frame == last_ + 1 && s.battle == battle_ && s.owner == owner_ && view == view_;
    }
public:
    bool ready(uint32_t need, uint32_t frame, const Sight& s, uint64_t view) const {
        return need && count_ >= need && frame == s.frame && follows(s, view) && !s.battle->refused.load();
    }
    // Called on the first omission, and again if a later part of the graph comes after a present.
    void require_cover(uint32_t frame) {
        lost_ |= needed_ && required_ != frame;
        needed_ = true;
        required_ = frame;
    }
    void discard() { count_ = 0; lost_ = needed_; }
    bool needed() const { return needed_; }
    bool protected_picture() const { return needed_ || blocked_; }
    static bool current(uint32_t frame, const Sight* s, Shown shown, bool alone, bool discarded) {
        return alone && s && s->frame == frame && s->battle && !s->battle->refused.load() && shown == Shown::Ours && !discarded;
    }
    bool may_present(uint32_t frame, bool again, bool fresh) {
        if (again) return !protected_picture();
        if (!needed_) return true;           // only a successful present can unblock repeats
        blocked_ = true;
        needed_ = false;
        const bool safe = !lost_ && required_ == frame && fresh;
        lost_ = false;
        if (safe) return true;
        count_ = 0;
        return false;
    }
    void presented(const Sight* s, uint64_t view) {
        blocked_ = false;
        if (!s || !view || !s->owner || !s->battle || s->battle->refused.load()) {
            count_ = 0;
            battle_.reset();
            return;
        }
        count_ = follows(*s, view) ? std::min(count_ + 1, 300u) : 1;
        last_ = s->frame;
        battle_ = s->battle;
        owner_ = s->owner;
        view_ = view;
    }
};

class SightHistory {
    static constexpr unsigned n = Sight::kSide;
    using Field = std::array<float, n * n>;
    Field current_{}, alternate_{};
    std::weak_ptr<SightBattle> battle_;
    uint64_t owner_ = 0, last_ = 0;
    float x_ = 0, z_ = 0, cell_ = 0;
    bool saved_ = false;
public:
    using Expanded = std::array<float, 4 * n * n>;
    void clear() { owner_ = 0; }
    // The field lies in the world, so a camera that jumps leaves it alone. A change that is running also goes on after frames without it: its
    // share is of the time since it began.
    void update(const Sight& view, uint64_t frame, Expanded& out) {
        const bool missed = last_ + 1 != frame && !view.alternate;
        const bool first = view.reset || !owner_ || owner_ != view.owner || missed || battle_.lock() != view.battle ||
                           view.center[0] != x_ || view.center[1] != z_ || view.cell != cell_;
        if (first) saved_ = false;
        if (view.restore && saved_) current_ = alternate_;
        auto& next = view.alternate ? alternate_ : current_;
        for (size_t i = 0; i < next.size(); ++i) {
            const float now = view.covered[i] / 255.0f;
            if (first) current_[i] = now;
            next[i] = std::lerp(current_[i], now, view.weight);
        }
        if (view.alternate) saved_ = true;
        owner_ = view.owner;
        x_ = view.center[0];
        z_ = view.center[1];
        cell_ = view.cell;
        last_ = frame;
        battle_ = view.battle;
        // The copy uses nearest sampling. Only projection filters the doubled field.
        for (unsigned y = 0; y < n * 2; ++y)
            for (unsigned x = 0; x < n * 2; ++x)
                out[y * (n * 2) + x] = next[(y / 2) * n + x / 2];
    }
};
}  // namespace nxrt::own
