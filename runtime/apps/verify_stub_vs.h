// SPDX-License-Identifier: GPL-3.0-or-later
// The vertex shader the shader verifier (shader_verify.cpp) draws a fragment shader with: one triangle that covers the whole target,
// and every Location input of the fragment shader written by a vertex output of the same Location, Component, component count and type,
// with a given value per vertex (so a float input is interpolated across the target and an integer one is flat). Our own code, written
// directly as SPIR-V 1.3 words like nvn_tess_gen.h; header-only, so a test can check the words with spirv-val.
#pragma once

#include <cstdint>
#include <array>
#include <cstring>
#include <vector>

namespace nxrt::nvn::be::verifyvs {

enum class Kind : uint8_t { Float, Sint, Uint };

struct Out {
    uint32_t location = 0, component = 0, components = 4;   // 1..4
    Kind kind = Kind::Float;
    uint32_t value[3][4] = {};                               // per vertex, per component (the bits)
};

// The words of the module. Vertices 0..2 sit at (-1,-1), (3,-1), (-1,3): the triangle covers clip space [-1,1]^2.
inline std::vector<uint32_t> build(const std::vector<Out>& outs) {
    std::vector<uint32_t> w;
    uint32_t next = 1;
    auto id = [&] { return next++; };
    auto op = [&](uint32_t code, std::initializer_list<uint32_t> args) {
        w.push_back((static_cast<uint32_t>(args.size() + 1) << 16) | code);
        w.insert(w.end(), args.begin(), args.end());
    };
    std::vector<uint32_t> types, decos, globals, body;   // sections, joined in module order at the end
    auto emit = [&](std::vector<uint32_t>& sec, uint32_t code, std::vector<uint32_t> args) {
        sec.push_back((static_cast<uint32_t>(args.size() + 1) << 16) | code);
        sec.insert(sec.end(), args.begin(), args.end());
    };
    enum : uint32_t { OpTypeVoid = 19, OpTypeFunction = 33, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeArray = 28,
                      OpTypePointer = 32, OpConstant = 43, OpConstantComposite = 44, OpVariable = 59, OpFunction = 54, OpLabel = 248,
                      OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpReturn = 253, OpFunctionEnd = 56, OpDecorate = 71 };
    enum : uint32_t { Input = 1, Output = 3, Private = 6 };
    enum : uint32_t { DecoBuiltIn = 11, DecoLocation = 30, DecoComponent = 31, DecoFlat = 14 };

    const uint32_t t_void = id(), t_fn = id(), t_f32 = id(), t_i32 = id(), t_u32 = id();
    emit(types, OpTypeVoid, {t_void});
    emit(types, OpTypeFunction, {t_fn, t_void});
    emit(types, OpTypeFloat, {t_f32, 32});
    emit(types, OpTypeInt, {t_i32, 32, 1});
    emit(types, OpTypeInt, {t_u32, 32, 0});
    const uint32_t c_three = id();
    emit(types, OpConstant, {t_u32, c_three, 3});
    // vector types by (kind, components), made on demand
    uint32_t vec[3][5] = {};
    auto scalar_of = [&](Kind k) { return k == Kind::Float ? t_f32 : k == Kind::Sint ? t_i32 : t_u32; };
    auto type_of = [&](Kind k, uint32_t n) {
        uint32_t& t = vec[static_cast<int>(k)][n];
        if (!t) {
            if (n == 1) t = scalar_of(k);
            else { t = id(); emit(types, OpTypeVector, {t, scalar_of(k), n}); }
        }
        return t;
    };
    auto constant = [&](Kind k, uint32_t n, const uint32_t* bits) {
        std::vector<uint32_t> parts;
        for (uint32_t c = 0; c < n; ++c) { const uint32_t cid = id(); emit(types, OpConstant, {scalar_of(k), cid, bits[c]}); parts.push_back(cid); }
        if (n == 1) return parts[0];
        const uint32_t v = id();
        std::vector<uint32_t> a = {type_of(k, n), v};
        a.insert(a.end(), parts.begin(), parts.end());
        emit(types, OpConstantComposite, a);
        return v;
    };
    // pointer types, one per (storage class, type): SPIR-V forbids declaring the same non-aggregate type twice
    std::vector<std::array<uint32_t, 3>> ptrs;
    auto ptr_to = [&](uint32_t sc, uint32_t t) {
        for (const auto& p : ptrs) if (p[0] == sc && p[1] == t) return p[2];
        const uint32_t p = id();
        emit(types, OpTypePointer, {p, sc, t});
        ptrs.push_back({sc, t, p});
        return p;
    };
    // a Private array<T, 3> initialised with the three vertex values, and the Output variable it feeds
    struct Item { uint32_t arr_var, out_var, ptr_priv_elem, elem_type; };
    auto add_item = [&](Kind k, uint32_t n, const uint32_t (*vals)[4], uint32_t* out_var_id) {
        const uint32_t t = type_of(k, n), t_arr = id();
        emit(types, OpTypeArray, {t_arr, t, c_three});
        const uint32_t p_arr = ptr_to(Private, t_arr), p_elem = ptr_to(Private, t), p_out = ptr_to(Output, t);
        const uint32_t e0 = constant(k, n, vals[0]), e1 = constant(k, n, vals[1]), e2 = constant(k, n, vals[2]);
        const uint32_t init = id();
        emit(types, OpConstantComposite, {t_arr, init, e0, e1, e2});
        const uint32_t arr = id(), out = id();
        emit(globals, OpVariable, {p_arr, arr, Private, init});
        emit(globals, OpVariable, {p_out, out, Output});
        *out_var_id = out;
        return Item{arr, out, p_elem, t};
    };

    // gl_VertexIndex and gl_Position
    const uint32_t p_in_i32 = ptr_to(Input, t_i32);
    const uint32_t v_vid = id();
    emit(globals, OpVariable, {p_in_i32, v_vid, Input});
    emit(decos, OpDecorate, {v_vid, DecoBuiltIn, 42});
    const float pos[3][4] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
    uint32_t pos_bits[3][4];
    std::memcpy(pos_bits, pos, sizeof pos);
    uint32_t v_pos = 0;
    std::vector<Item> items;
    items.push_back(add_item(Kind::Float, 4, pos_bits, &v_pos));
    emit(decos, OpDecorate, {v_pos, DecoBuiltIn, 0});
    std::vector<uint32_t> iface = {v_vid, v_pos};
    for (const Out& o : outs) {
        uint32_t v = 0;
        items.push_back(add_item(o.kind, o.components, o.value, &v));
        emit(decos, OpDecorate, {v, DecoLocation, o.location});
        if (o.component) emit(decos, OpDecorate, {v, DecoComponent, o.component});
        if (o.kind != Kind::Float) emit(decos, OpDecorate, {v, DecoFlat});
        iface.push_back(v);
    }

    // main: i = gl_VertexIndex; out[k] = arr[k][i]
    const uint32_t f_main = id(), l_entry = id(), vid = id();
    emit(body, OpFunction, {t_void, f_main, 0, t_fn});
    emit(body, OpLabel, {l_entry});
    emit(body, OpLoad, {t_i32, vid, v_vid});
    for (const Item& it : items) {
        const uint32_t ptr = id(), val = id();
        emit(body, OpAccessChain, {it.ptr_priv_elem, ptr, it.arr_var, vid});
        emit(body, OpLoad, {it.elem_type, val, ptr});
        emit(body, OpStore, {it.out_var, val});
    }
    emit(body, OpReturn, {});
    emit(body, OpFunctionEnd, {});

    // the module, in the order the specification asks
    w = {0x07230203u, 0x00010300u, 0u, 0u, 0u};
    op(17, {1});          // OpCapability Shader
    op(14, {0, 1});       // OpMemoryModel Logical GLSL450
    {
        std::vector<uint32_t> a = {0, f_main, 0x6e69616du, 0u};   // Vertex, %main, "main"
        a.insert(a.end(), iface.begin(), iface.end());
        w.push_back((static_cast<uint32_t>(a.size() + 1) << 16) | 15u);   // OpEntryPoint
        w.insert(w.end(), a.begin(), a.end());
    }
    w.insert(w.end(), decos.begin(), decos.end());
    w.insert(w.end(), types.begin(), types.end());
    w.insert(w.end(), globals.begin(), globals.end());
    w.insert(w.end(), body.begin(), body.end());
    w[3] = next;          // bound
    return w;
}

}  // namespace nxrt::nvn::be::verifyvs
