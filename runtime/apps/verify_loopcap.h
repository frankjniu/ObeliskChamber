// SPDX-License-Identifier: GPL-3.0-or-later
// The shader verifier's loop budget (shader_verify.cpp): seeded constant-buffer words that a loop reads as its count (light counts,
// skinning weights, sample counts) make it run hundreds of millions of times per invocation, and the driver resets the GPU (Dec 7 desktop
// run: 4a236485, 8c669d66, 6e5c2321). This gives every invocation one budget of loop-header passes, shared by all its loops (nested ones
// and those in called functions too, so the total work stays bounded): a Private uint counter, 0 at the start of the invocation, counted
// up in every structured loop header (OpLoopMerge); once it reaches `cap` each loop leaves through its merge block. A and B get the same
// budget; a shader whose loops pass their headers fewer than `cap` times in all is unchanged.
// Loops left alone (counted in `skipped`): a header that branches somewhere other than its body and merge (OpSwitch), and, where the cap
// adds a header -> merge edge (header ending in OpBranch), a merge block that starts with OpPhi or is OpUnreachable, or a loop whose
// blocks define an id used at or after the merge (the new edge would break dominance). Our own code; header-only.
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace nxrt::nvn::be::verifyloopcap {

struct Result {
    uint32_t capped = 0, skipped = 0;
};

// False with `why` on a module it cannot parse; true otherwise (also when there are no loops: out == in).
inline bool add(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, uint32_t cap, Result& res, std::string& why) {
    enum : uint32_t { OpEntryPoint = 15, OpTypeBool = 20, OpTypeInt = 21, OpConstant = 43, OpTypePointer = 32, OpFunction = 54,
                      OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpIAdd = 128, OpULessThan = 176, OpLogicalOr = 166,
                      OpLogicalAnd = 167, OpLogicalNot = 168, OpPhi = 245, OpLoopMerge = 246, OpLabel = 248, OpBranch = 249,
                      OpBranchConditional = 250, OpUnreachable = 255, OpLine = 8, OpNoLine = 317 };
    enum : uint32_t { StoragePrivate = 6 };
    if (in.size() < 5 || in[0] != 0x07230203u) { why = "not a SPIR-V module"; return false; }
    struct Inst { size_t at; uint32_t op, len; };
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        const uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) { why = "malformed module"; return false; }
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    uint32_t bound = in[3];
    uint32_t t_uint = 0, t_bool = 0, t_ptr = 0;
    size_t first_fn = SIZE_MAX;
    for (size_t k = 0; k < insts.size(); ++k) {
        const Inst& n = insts[k];
        const uint32_t* w = &in[n.at];
        if (n.op == OpFunction) { first_fn = k; break; }
        if (n.op == OpTypeInt && n.len == 4 && w[2] == 32 && w[3] == 0 && !t_uint) t_uint = w[1];
        if (n.op == OpTypeBool && !t_bool) t_bool = w[1];
    }
    if (first_fn == SIZE_MAX) { out = in; return true; }
    if (t_uint)
        for (size_t k = 0; k < first_fn; ++k) {
            const uint32_t* w = &in[insts[k].at];
            if (insts[k].op == OpTypePointer && insts[k].len == 4 && w[2] == StoragePrivate && w[3] == t_uint) { t_ptr = w[1]; break; }
        }
    // the result id an instruction inside a function defines (0: none). Instructions without a result are listed; every other one has a
    // result type then a result id (a wrong guess only adds ids, which makes edge_safe stricter)
    auto result_of = [&](const Inst& n) -> uint32_t {
        static const std::set<uint32_t> none = {8, 317, 56, 62, 63, 64, 99, 218, 219, 220, 221, 224, 225, 228, 246, 247, 249, 250, 251,
                                                252, 253, 254, 255, 256, 257, 4416, 5364, 5365, 5380};
        const uint32_t* w = &in[n.at];
        if (n.op == OpLabel) return w[1];
        if (none.count(n.op) || n.len < 3) return 0;
        return w[2];
    };
    std::vector<std::pair<uint32_t, size_t>> labels;   // id, instruction index
    std::vector<size_t> fn_end(insts.size(), insts.size());
    for (size_t k = first_fn, start = first_fn; k < insts.size(); ++k) {
        if (insts[k].op == OpLabel) labels.push_back({in[insts[k].at + 1], k});
        if (insts[k].op == OpFunction) start = k;
        if (insts[k].op == OpFunctionEnd) for (size_t j = start; j <= k; ++j) fn_end[j] = k;
    }
    auto label_index = [&](uint32_t id) -> size_t {
        for (const auto& [lid, k] : labels) if (lid == id) return k;
        return SIZE_MAX;
    };
    // a new header -> merge edge is safe when nothing defined inside the loop (between the header and the merge label in layout order,
    // which structured control flow keeps) is used at or after the merge in the same function
    auto edge_safe = [&](size_t header_label, size_t merge_label) {
        if (merge_label == SIZE_MAX || merge_label <= header_label) return false;
        size_t j = merge_label + 1;
        while (j < insts.size() && (insts[j].op == OpLine || insts[j].op == OpNoLine)) ++j;
        if (j >= insts.size() || insts[j].op == OpPhi || insts[j].op == OpUnreachable) return false;
        std::set<uint32_t> defs;
        for (size_t k = header_label; k < merge_label; ++k) if (uint32_t r = result_of(insts[k])) defs.insert(r);
        for (size_t k = merge_label + 1; k <= fn_end[merge_label] && k < insts.size(); ++k)
            for (uint32_t i = 1; i < insts[k].len; ++i)
                if (defs.count(in[insts[k].at + i])) return false;   // a literal equal to an id only makes this stricter
        return true;
    };
    struct Loop { size_t merge_inst, term_inst; uint32_t merge; int kind; };   // kind 0: OpBranch, 1: false->merge, 2: true->merge
    std::vector<Loop> loops;
    for (size_t k = first_fn, header = first_fn; k + 1 < insts.size(); ++k) {
        if (insts[k].op == OpLabel) header = k;
        if (insts[k].op != OpLoopMerge) continue;
        const uint32_t merge = in[insts[k].at + 1];
        const Inst& t = insts[k + 1];
        const uint32_t* tw = &in[t.at];
        int kind = -1;
        if (t.op == OpBranch && t.len == 2 && tw[1] != merge && edge_safe(header, label_index(merge))) kind = 0;
        else if (t.op == OpBranchConditional && t.len >= 4 && tw[3] == merge && tw[2] != merge) kind = 1;
        else if (t.op == OpBranchConditional && t.len >= 4 && tw[2] == merge && tw[3] != merge) kind = 2;
        if (kind < 0) { ++res.skipped; continue; }
        loops.push_back({k, k + 1, merge, kind});
    }
    if (loops.empty()) { out = in; return true; }
    // new types, constants and the budget variable, before the first function
    std::vector<uint32_t> globals;
    if (!t_uint) { t_uint = bound++; globals.insert(globals.end(), {(4u << 16) | OpTypeInt, t_uint, 32u, 0u}); }
    if (!t_bool) { t_bool = bound++; globals.insert(globals.end(), {(2u << 16) | OpTypeBool, t_bool}); }
    if (!t_ptr) { t_ptr = bound++; globals.insert(globals.end(), {(4u << 16) | OpTypePointer, t_ptr, StoragePrivate, t_uint}); }
    const uint32_t c_zero = bound++, c_one = bound++, c_cap = bound++, budget = bound++;
    globals.insert(globals.end(), {(4u << 16) | OpConstant, t_uint, c_zero, 0u});
    globals.insert(globals.end(), {(4u << 16) | OpConstant, t_uint, c_one, 1u});
    globals.insert(globals.end(), {(4u << 16) | OpConstant, t_uint, c_cap, cap});
    // Private variables are per invocation and take their initializer at its start
    globals.insert(globals.end(), {(5u << 16) | OpVariable, t_ptr, budget, StoragePrivate, c_zero});
    const bool list_globals = in[1] >= 0x00010400u;   // SPIR-V 1.4+: entry points list every global they use, Private included
    std::vector<std::vector<uint32_t>> before(insts.size());   // words inserted before instruction k
    std::vector<std::vector<uint32_t>> replace(insts.size());  // replacement words for instruction k
    std::vector<bool> replaced(insts.size(), false);
    if (list_globals)
        for (size_t k = 0; k < first_fn; ++k)
            if (insts[k].op == OpEntryPoint) {
                const uint32_t* w = &in[insts[k].at];
                replace[k].assign(w, w + insts[k].len);
                replace[k].push_back(budget);
                replace[k][0] = ((insts[k].len + 1) << 16) | OpEntryPoint;
                replaced[k] = true;
            }
    for (const Loop& L : loops) {
        const uint32_t a = bound++, b = bound++, ok = bound++;
        auto& h = before[L.merge_inst];
        h.insert(h.end(), {(4u << 16) | OpLoad, t_uint, a, budget});
        h.insert(h.end(), {(5u << 16) | OpIAdd, t_uint, b, a, c_one});
        h.insert(h.end(), {(3u << 16) | OpStore, budget, b});
        h.insert(h.end(), {(5u << 16) | OpULessThan, t_bool, ok, b, c_cap});
        const uint32_t* tw = &in[insts[L.term_inst].at];
        auto& r = replace[L.term_inst];
        replaced[L.term_inst] = true;
        if (L.kind == 0) {
            r = {(4u << 16) | OpBranchConditional, ok, tw[1], L.merge};
        } else if (L.kind == 1) {   // stay while cond and ok
            const uint32_t c2 = bound++;
            h.insert(h.end(), {(5u << 16) | OpLogicalAnd, t_bool, c2, tw[1], ok});
            r = {(4u << 16) | OpBranchConditional, c2, tw[2], tw[3]};
        } else {                     // leave when cond or !ok
            const uint32_t nk = bound++, c2 = bound++;
            h.insert(h.end(), {(4u << 16) | OpLogicalNot, t_bool, nk, ok});
            h.insert(h.end(), {(5u << 16) | OpLogicalOr, t_bool, c2, tw[1], nk});
            r = {(4u << 16) | OpBranchConditional, c2, tw[2], tw[3]};
        }
        ++res.capped;
    }
    out.assign(in.begin(), in.begin() + 5);
    out[3] = bound;
    for (size_t k = 0; k < insts.size(); ++k) {
        if (k == first_fn) out.insert(out.end(), globals.begin(), globals.end());
        out.insert(out.end(), before[k].begin(), before[k].end());
        if (replaced[k]) out.insert(out.end(), replace[k].begin(), replace[k].end());
        else out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(insts[k].at), in.begin() + static_cast<std::ptrdiff_t>(insts[k].at + insts[k].len));
    }
    return true;
}

}  // namespace nxrt::nvn::be::verifyloopcap
