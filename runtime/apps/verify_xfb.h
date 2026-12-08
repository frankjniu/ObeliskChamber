// SPDX-License-Identifier: GPL-3.0-or-later
// The shader verifier's capture of a vertex shader's outputs (shader_verify.cpp): adds transform feedback to a translated vertex shader so
// that every Location output, whole and as declared, goes to buffer 0 in Location order, and gl_Position (a standalone variable or the
// member of the translator's gl_PerVertex block) to buffer 1. Unlike the runtime's spirv_add_xfb (nvn_spirv_patch.cpp), which narrows
// outputs to the game's stream-out layout, this keeps every component so two translations compare word for word. Our own code;
// header-only.
//
// Buffer 0 has a fixed layout: (Location L, Component C) at byte 16*L + 4*C, stride 16 * (highest Location + 1). Two translations that
// declare their outputs differently (one vec4 or two vec2, an unused output dropped) then still put each value at the same place, and
// unwritten gaps keep the buffer's fill pattern in both. Limit: transform feedback writes every captured word on every draw, so an output
// the shader declares but never writes holds undefined data; the verifier's "untested" check cannot see that for vertex shaders.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace nxrt::nvn::be::verifyxfb {

struct Slot {
    uint32_t location = 0, component = 0, words = 0, offset = 0;   // 32-bit words of the output, byte offset in a captured vertex
    bool is_float = true;
};

struct Layout {
    std::vector<Slot> slots;          // buffer 0, Location order
    uint32_t stride = 0;              // bytes of one vertex in buffer 0 (0: no Location output)
    bool position = false;            // buffer 1 holds gl_Position (16 bytes a vertex)
};

// False with `why` when the module has a shape this does not handle: 64-bit or 16-bit outputs or vertex inputs, overlapping outputs, an
// output that is not a scalar or vector with a Location, a built-in or the gl_PerVertex block (arrays, other structs), more than one entry
// point, an existing Xfb mode.
inline bool add(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, Layout& lay, std::string& why) {
    enum : uint32_t { OpCapability = 17, OpEntryPoint = 15, OpExecutionMode = 16, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23,
                      OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpVariable = 59, OpDecorate = 71, OpMemberDecorate = 72 };
    enum : uint32_t { DecBuiltIn = 11, DecLocation = 30, DecComponent = 31, DecOffset = 35, DecXfbBuffer = 36, DecXfbStride = 37, BuiltInPosition = 0,
                      StorageInput = 1, StorageOutput = 3, CapTransformFeedback = 53, ExecXfb = 11 };
    if (in.size() < 5 || in[0] != 0x07230203u) { why = "not a SPIR-V module"; return false; }
    struct Inst { size_t at; uint32_t op, len; };
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        const uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) { why = "malformed module"; return false; }
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    std::map<uint32_t, uint32_t> scalar_bits, scalar_float;               // type id -> width, 1 = float
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> vec;                 // type id -> (component type, count)
    std::map<uint32_t, uint32_t> ptr_pointee;                              // input/output pointer type -> pointee
    std::map<uint32_t, uint32_t> location, component;                      // variable -> Location, Component
    std::map<uint32_t, uint32_t> out_vars, in_vars;                        // output / input variable -> pointer type
    std::map<uint32_t, bool> var_position, var_builtin;                    // variable decorated BuiltIn Position / any BuiltIn
    std::map<uint32_t, uint32_t> struct_position_member;                   // struct type -> member index decorated BuiltIn Position
    std::map<uint32_t, bool> is_struct;
    uint32_t entry = 0, entries = 0;
    size_t cap_end = 0, entry_end = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpCapability) cap_end = n.at + n.len;
        if (n.op == OpEntryPoint) { if (!entry) entry = w[2]; ++entries; entry_end = n.at + n.len; }
        if (n.op == OpExecutionMode) { entry_end = n.at + n.len; if (n.len >= 3 && w[2] == ExecXfb) { why = "already has transform feedback"; return false; } }
        if (n.op == OpTypeInt && n.len >= 4) scalar_bits[w[1]] = w[2], scalar_float[w[1]] = 0;
        else if (n.op == OpTypeFloat && n.len >= 3) scalar_bits[w[1]] = w[2], scalar_float[w[1]] = 1;
        else if (n.op == OpTypeVector && n.len == 4) vec[w[1]] = {w[2], w[3]};
        else if (n.op == OpTypeStruct) is_struct[w[1]] = true;
        else if (n.op == OpTypeArray) is_struct[w[1]] = false;   // known, not a scalar/vector: rejected below
        else if (n.op == OpTypePointer && n.len == 4 && (w[2] == StorageOutput || w[2] == StorageInput)) ptr_pointee[w[1]] = w[3];
        else if (n.op == OpVariable && n.len >= 4 && w[3] == StorageOutput) out_vars[w[2]] = w[1];
        else if (n.op == OpVariable && n.len >= 4 && w[3] == StorageInput) in_vars[w[2]] = w[1];
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecLocation) location[w[1]] = w[3];
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecComponent) component[w[1]] = w[3];
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecBuiltIn) { var_builtin[w[1]] = true; if (w[3] == BuiltInPosition) var_position[w[1]] = true; }
        else if (n.op == OpMemberDecorate && n.len >= 5 && w[3] == DecBuiltIn && w[4] == BuiltInPosition) struct_position_member[w[1]] = w[2];
    }
    if (!entry || !cap_end || !entry_end) { why = "no entry point"; return false; }
    if (entries > 1) { why = "more than one entry point"; return false; }
    // 32-bit scalar or vector: (component type, count, float), else false
    auto plain = [&](uint32_t t, uint32_t& count, bool& is_float) {
        uint32_t comp = t;
        count = 1;
        if (vec.count(t)) comp = vec[t].first, count = vec[t].second;
        if (!scalar_bits.count(comp) || scalar_bits[comp] != 32) return false;
        is_float = scalar_float[comp] != 0;
        return true;
    };
    for (const auto& [v, pt] : in_vars) {   // vertex attributes are fed as 32-bit components
        uint32_t count = 0;
        bool f = false;
        if (location.count(v) && !plain(ptr_pointee[pt], count, f)) { why = "vertex input at location " + std::to_string(location[v]) + " is not a 32-bit scalar or vector"; return false; }
    }
    // buffer 0: the Location outputs at fixed places
    std::vector<uint32_t> decos;
    std::vector<std::pair<uint32_t, uint32_t>> loc_decos;   // variable, offset
    std::map<uint32_t, uint32_t> owner;                     // word slot 4*L + C -> variable
    uint32_t max_loc = 0;
    for (const auto& [v, pt] : out_vars) {
        if (!location.count(v)) {
            const uint32_t t = ptr_pointee[pt];
            if (var_builtin.count(v) || (is_struct.count(t) && is_struct[t] && struct_position_member.count(t))) continue;
            why = "output variable " + std::to_string(v) + " has no Location and is not a built-in";
            return false;
        }
        const uint32_t loc = location[v], comp = component.count(v) ? component[v] : 0;
        uint32_t count = 0;
        bool f = true;
        if (!plain(ptr_pointee[pt], count, f)) { why = "output at location " + std::to_string(loc) + " is not a 32-bit scalar or vector"; return false; }
        if (comp + count > 4) { why = "output at location " + std::to_string(loc) + " runs past component 3"; return false; }
        for (uint32_t c = comp; c < comp + count; ++c)
            if (!owner.emplace(4 * loc + c, v).second) { why = "outputs overlap at location " + std::to_string(loc); return false; }
        const uint32_t off = 16 * loc + 4 * comp;
        lay.slots.push_back({loc, comp, count, off, f});
        loc_decos.push_back({v, off});
        max_loc = std::max(max_loc, loc);
    }
    lay.stride = loc_decos.empty() ? 0 : 16 * (max_loc + 1);
    for (const auto& [v, off] : loc_decos) {
        decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecXfbBuffer, 0u});
        decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecXfbStride, lay.stride});
        decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecOffset, off});
    }
    // buffer 1: gl_Position
    for (const auto& [v, pt] : out_vars) {
        const uint32_t t = ptr_pointee[pt];
        if (var_position.count(v)) {
            decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecXfbBuffer, 1u});
            decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecXfbStride, 16u});
            decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecOffset, 0u});
            lay.position = true;
        } else if (is_struct.count(t) && struct_position_member.count(t)) {
            decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecXfbBuffer, 1u});
            decos.insert(decos.end(), {(4u << 16) | OpDecorate, v, DecXfbStride, 16u});
            decos.insert(decos.end(), {(5u << 16) | OpMemberDecorate, t, struct_position_member[t], DecOffset, 0u});
            lay.position = true;
        }
    }
    if (loc_decos.empty() && !lay.position) { why = "no outputs to capture"; return false; }
    // capability after the last OpCapability, execution mode after the entry point / last execution mode, decorations after them
    // (annotations follow the debug section; putting them right before the first existing annotation keeps the order valid)
    size_t first_anno = 0;
    for (const Inst& n : insts)
        if (n.op == OpDecorate || n.op == OpMemberDecorate || n.op == 73 /*OpDecorationGroup*/ || n.op == 332 /*OpDecorateId*/) { first_anno = n.at; break; }
    if (!first_anno) { why = "no decorations"; return false; }
    out.assign(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(cap_end));
    out.insert(out.end(), {(2u << 16) | OpCapability, CapTransformFeedback});
    out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(cap_end), in.begin() + static_cast<std::ptrdiff_t>(entry_end));
    out.insert(out.end(), {(3u << 16) | OpExecutionMode, entry, ExecXfb});
    out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(entry_end), in.begin() + static_cast<std::ptrdiff_t>(first_anno));
    out.insert(out.end(), decos.begin(), decos.end());
    out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(first_anno), in.end());
    return true;
}

}  // namespace nxrt::nvn::be::verifyxfb
