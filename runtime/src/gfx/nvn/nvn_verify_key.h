// What a shader binding is, independent of the translator's numbering: the key the shader verifier (runtime/apps/shader_verify.cpp)
// matches two translations' bindings by, and the name [nvn] verify_capture files a captured binding under (nvn_replay.cpp), so a capture
// replays into the binding with the same meaning in either translation.
#pragma once

#include <cstdio>
#include <string>

#include "nvn_shaders.h"

namespace nxrt::nvn::be {

// by_slot: one side has no results.tsv row, so storage buffers are matched by the translator's slot on both sides.
inline std::string verify_meaning_key(const DescriptorBinding& b, bool by_slot) {
    const NvnMeaning& n = b.nvn;
    const std::string where = "s" + std::to_string(b.set) + "b" + std::to_string(b.binding);
    char k[96];
    switch (b.type) {
    case DescriptorType::UniformBuffer:
        if (n.source == NvnSource::SupportBuffer) return "support";
        std::snprintf(k, sizeof k, "cb%d", n.bank);
        return n.bank >= 0 ? k : where;
    case DescriptorType::StorageBuffer:
        if (!by_slot && n.c0_offset >= 0) { std::snprintf(k, sizeof k, "sb@c%d+0x%x", n.bank < 0 ? 0 : n.bank, n.c0_offset); return k; }
        std::snprintf(k, sizeof k, "sb#%d", n.sb_slot);
        return n.sb_slot >= 0 ? k : where;
    default:
        std::snprintf(k, sizeof k, "%s%d:%d/%s/f%u", b.type == DescriptorType::StorageImage ? "img" : "tex", n.bank, n.word,
                      sampler_type_text(b.image).c_str(), b.image.format);
        // a handle the names did not give: the numbers are all that tells two such bindings apart
        return (n.bank < 0 && !n.default_bank) || n.word < 0 ? std::string(k) + "@" + where : std::string(k);
    }
}

}  // namespace nxrt::nvn::be
