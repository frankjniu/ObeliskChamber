// SPDX-License-Identifier: GPL-3.0-or-later
// Whole pictures for the steps between the scene and the last one (own_blurs.h, own_focus.h). Each step reads the picture of the one before it and
// writes a new one, so two of a size are enough for all of them, however many run in a frame.
#pragma once
#include <volk.h>

#include <cstdint>

#include "nxrt/gfx.h"
#include "own_pipelines.h"

namespace nxrt::own {

struct Shared;
class Retired;

// Essential targets. A new low in pixel count gets a try even during a shortage. After the first refusal give the latest size
// one early try when older pictures return their memory, then use the pipeline retry intervals.
class PictureRetry {
public:
    bool waits(uint64_t frame, VkExtent2D size, const Retired& retired) const;
    bool failed(uint64_t frame, VkExtent2D size, const Retired& retired, bool resizing);
private:
    bool paused(uint64_t frame, const Retired& retired) const;
    uint64_t again_ = 0, returned_ = 0;
    uint64_t smallest_ = UINT64_MAX;
    unsigned failures_ = 0;
    bool early_ = false;
};

// There was no memory for a picture, or for one of several that are needed together. It is not tried again in each frame, which would be a stutter in each,
// but kPipelineRetry frames later or at another size.
struct NotMade {
    uint64_t at = 0;                      // the frame. 0: nothing failed
    VkExtent2D size = {};
    uint64_t frames = kPipelineRetry;     // so many are waited
    bool waits(uint64_t frame, VkExtent2D e) const { return at && size.width == e.width && size.height == e.height && frame - at < frames; }
    bool note(bool made, uint64_t frame, VkExtent2D e) {
        *this = made ? NotMade{} : NotMade{frame, e};
        return made;
    }
};

// Like the personal shadow map, try again after 8 frames, doubling to 120. One clock per resource,
// shared by its slots so that one shortage does not turn into four attempts in as many frames.
class AllocationRetry {
public:
    bool waits(uint64_t frame) const { return frame < again_; }
    bool note(bool made, uint64_t frame);
private:
    uint64_t again_ = 0;
    unsigned delay_ = 0;
};

class Shortage : public AllocationRetry {
public:
    bool note(bool made, const char* name, uint64_t bytes, uint64_t frame = 0);   // gives made

private:
    bool told_ = false;
};

class Targets {
public:
    static constexpr uint64_t kFreeAfter = 120;   // finished frames without a use: a guess, two seconds at 60 a second. An effect that comes back sooner finds
                                                  // its memory, and a cutscene that is over gives it to what comes next
    static constexpr uint64_t kAgainAfter = kPipelineRetry;   // frames until one that could not be made is tried again
    // A picture of kSceneFormat to draw on, other than `read` and `also`, which are still needed. Nothing of what it held is kept. Good until the second take of this size
    // after it. Null: there is no memory for it.
    const gfx::Image* take(const Shared& shared, uint64_t frame, VkExtent2D size, VkImageView read, VkImageView also = VK_NULL_HANDLE);
    // Once for each finished frame: gives back what was not used for a while.
    void end(const Shared& shared, uint64_t frame);
    void shutdown(gfx::Device& dev);

private:
    struct Target {
        gfx::Image image;
        uint64_t used = 0;                // the frame
    };
    Target targets_[5];                   // two of the size the scene is drawn at, two of the finished one's, one of the late effects'
    NotMade none_;
};

}  // namespace nxrt::own
