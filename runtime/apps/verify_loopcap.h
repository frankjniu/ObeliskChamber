// SPDX-License-Identifier: GPL-3.0-or-later
// The shader verifier's loop cap (shader_verify.cpp): seeded constant-buffer words that a loop reads as its count (light counts, skinning
// weights, sample counts) make it run hundreds of millions of times per invocation, and the driver resets the GPU (Dec 7 desktop run:
// 4a236485, 8c669d66, 6e5c2321). This adds to every structured loop (OpLoopMerge) a per-invocation counter of header passes that leaves
// the loop once it reaches `cap`. A and B get the same cap, so the comparison stays fair; a loop the game runs fewer than `cap` times
// (per invocation, all its entries together) is unchanged. A loop whose header branches somewhere other than its body and merge, or
// whose merge block starts with OpPhi when a new edge would be added, is left alone and counted in `skipped`. Our own code; header-only.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::nvn::be::verifyloopcap {

struct Result {
    uint32_t capped = 0, skipped = 0;
};

// False with `why` on a module it cannot parse; true otherwise (also when there are no loops: out == in).
inline bool add(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, uint32_t cap, Result& res, std::string& why) {
    enum : uint32_t { OpTypeBool = 20, OpTypeInt = 21, OpConstant = 43, OpTypePointer = 32, OpFunction = 54, OpVariable = 59,
                      OpLoad = 61, OpStore = 62, OpIAdd = 128, OpULessThan = 176, OpLogicalOr = 166, OpLogicalAnd = 167,
                      OpLogicalNot = 168, OpPhi = 245, OpLoopMerge = 246, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250,
                      OpFunctionEnd = 56, OpLine = 8, OpNoLine = 317 };
    enum : uint32_t { StorageFunction = 7 };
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
            if (insts[k].op == OpTypePointer && insts[k].len == 4 && w[2] == StorageFunction && w[3] == t_uint) { t_ptr = w[1]; break; }
        }
    // which loops can take a cap: header terminator OpBranch to the body (adds an edge to the merge: no OpPhi there) or a conditional
    // branch with the merge as one target
    std::vector<std::pair<uint32_t, size_t>> labels;   // id, instruction index
    for (size_t k = first_fn; k < insts.size(); ++k)
        if (insts[k].op == OpLabel) labels.push_back({in[insts[k].at + 1], k});
    auto block_starts_with_phi = [&](uint32_t id) {
        for (const auto& [lid, k] : labels)
            if (lid == id) {
                size_t j = k + 1;
                while (j < insts.size() && (insts[j].op == OpLine || insts[j].op == OpNoLine)) ++j;
                return j < insts.size() && insts[j].op == OpPhi;
            }
        return true;   // unknown label: do not touch
    };
    struct Loop { size_t merge_inst, term_inst; uint32_t merge; int kind; };   // kind 0: OpBranch, 1: false->merge, 2: true->merge
    std::vector<Loop> loops;
    for (size_t k = first_fn; k + 1 < insts.size(); ++k) {
        if (insts[k].op != OpLoopMerge) continue;
        const uint32_t merge = in[insts[k].at + 1];
        const Inst& t = insts[k + 1];
        const uint32_t* tw = &in[t.at];
        int kind = -1;
        if (t.op == OpBranch && t.len == 2 && !block_starts_with_phi(merge)) kind = 0;
        else if (t.op == OpBranchConditional && t.len >= 4 && tw[3] == merge && tw[2] != merge) kind = 1;
        else if (t.op == OpBranchConditional && t.len >= 4 && tw[2] == merge && tw[3] != merge) kind = 2;
        if (kind < 0) { ++res.skipped; continue; }
        loops.push_back({k, k + 1, merge, kind});
    }
    if (loops.empty()) { out = in; return true; }
    // new types and constants, before the first function
    std::vector<uint32_t> globals;
    if (!t_uint) { t_uint = bound++; globals.insert(globals.end(), {(4u << 16) | OpTypeInt, t_uint, 32u, 0u}); }
    if (!t_bool) { t_bool = bound++; globals.insert(globals.end(), {(2u << 16) | OpTypeBool, t_bool}); }
    if (!t_ptr) { t_ptr = bound++; globals.insert(globals.end(), {(4u << 16) | OpTypePointer, t_ptr, StorageFunction, t_uint}); }
    const uint32_t c_zero = bound++, c_one = bound++, c_cap = bound++;
    globals.insert(globals.end(), {(4u << 16) | OpConstant, t_uint, c_zero, 0u});
    globals.insert(globals.end(), {(4u << 16) | OpConstant, t_uint, c_one, 1u});
    globals.insert(globals.end(), {(4u << 16) | OpConstant, t_uint, c_cap, cap});
    // per loop: its counter variable (in its function's first block) and the code before OpLoopMerge
    std::vector<uint32_t> counter(loops.size());
    for (uint32_t& c : counter) c = bound++;
    // function of each loop: the OpFunction before it
    std::vector<size_t> fn_of(loops.size());
    for (size_t li = 0; li < loops.size(); ++li) {
        size_t k = loops[li].merge_inst;
        while (insts[k].op != OpFunction) --k;
        fn_of[li] = k;
    }
    // where each function's variables go: after the first OpLabel and its leading OpVariables
    auto var_insert_at = [&](size_t fn) {
        size_t k = fn;
        while (insts[k].op != OpLabel) ++k;
        ++k;
        while (k < insts.size() && (insts[k].op == OpVariable || insts[k].op == OpLine || insts[k].op == OpNoLine)) ++k;
        return k;   // insert before instruction k
    };
    std::vector<std::vector<uint32_t>> before(insts.size());   // words inserted before instruction k
    std::vector<std::vector<uint32_t>> replace(insts.size());  // replacement words for instruction k (terminators)
    std::vector<bool> replaced(insts.size(), false);
    for (size_t li = 0; li < loops.size(); ++li) {
        const Loop& L = loops[li];
        auto& v = before[var_insert_at(fn_of[li])];
        v.insert(v.end(), {(5u << 16) | OpVariable, t_ptr, counter[li], StorageFunction, c_zero});
        const uint32_t a = bound++, b = bound++, ok = bound++;
        auto& h = before[L.merge_inst];
        h.insert(h.end(), {(4u << 16) | OpLoad, t_uint, a, counter[li]});
        h.insert(h.end(), {(5u << 16) | OpIAdd, t_uint, b, a, c_one});
        h.insert(h.end(), {(3u << 16) | OpStore, counter[li], b});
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
