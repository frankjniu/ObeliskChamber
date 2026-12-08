// SPDX-License-Identifier: MIT
// The --self-tests programs (SelfTests.cs runs them): synthetic Ampere instruction lists written here, nothing from any game.
// Groups: warp (the --warp-tests programs, also on 32-wide subgroups), drv (driver scenarios under host and graphics-state
// setups), tex (texture shapes, offsets, gathers and host answers), mem (global memory to storage buffers, bindless handles),
// op (AmpereEmit's dispatch, one or more programs per case), sreg (every special register in every stage), attr (attribute
// loads, stores, interpolation and geometry output in every stage), cf (control flow), ei (every emitter helper by reflection).
using Nx.Shaders.Ampere;
using Ryujinx.Common.Memory;
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using System.Linq;
using O = Nx.Shaders.Ampere.Operand;
using V = Ryujinx.Graphics.Shader.ShaderStage;

namespace SpirvHarness
{
    static partial class SelfTests
    {
        // ---- operands ----
        static O R(int n) => new(OperandKind.Reg, Reg: n);
        static O RS(int n, params string[] suffixes) => new(OperandKind.Reg, Reg: n, Suffixes: suffixes);
        static O NegR(int n) => new(OperandKind.Reg, Reg: n, Neg: true);
        static O AbsR(int n) => new(OperandKind.Reg, Reg: n, Abs: true);
        static O NotR(int n) => new(OperandKind.Reg, Reg: n, Not: true);
        static O P(int n, bool not = false) => new(OperandKind.Pred, Reg: n, Not: not);
        static O PT => P(7);
        static O NPT => P(7, true);
        static O U(int n) => new(OperandKind.UReg, Reg: n);
        static O UP(int n, bool not = false) => new(OperandKind.UPred, Reg: n, Not: not);
        static O I(uint n) => new(OperandKind.Imm, ImmBits: n);
        static O IN(long n) => new(OperandKind.Imm, ImmBits: (ulong)n);
        static O F(float f) => new(OperandKind.FImm, ImmBits: BitConverter.SingleToUInt32Bits(f), Text: f.ToString(System.Globalization.CultureInfo.InvariantCulture));
        static O SR(string n) => new(OperandKind.Special, Text: n);
        static O C(int b, int off) => new(OperandKind.CBuf, Bank: b, Offset: off);
        static O CI(int b, int off, int reg) => new(OperandKind.CBuf, Bank: b, Offset: off, IndexReg: reg);
        static O CU(int ub, int off, int reg = -1) => new(OperandKind.CBuf, Bank: ub, BankIsUReg: true, Offset: off, IndexReg: reg);
        static O CIU(int b, int off, int ureg) => new(OperandKind.CBuf, Bank: b, Offset: off, IndexReg: ureg, IndexIsUReg: true);
        static O M(int r, int off = 0) => new(OperandKind.Mem, Reg: r, Offset: off);
        static O MS(int r, int off, params string[] suffixes) => new(OperandKind.Mem, Reg: r, Offset: off, Suffixes: suffixes);
        static O MU(int r, int ureg, int off = 0) => new(OperandKind.Mem, Reg: r, Offset: off, IndexReg: ureg, IndexIsUReg: true);
        static O A(int off, int idx = -1) => new(OperandKind.Attr, Offset: off, IndexReg: idx);
        static O L(int index) => new(OperandKind.Label, Offset: index * 16);
        static O X(string t) => new(OperandKind.Other, Text: t);
        const int RZ = 255, TB = 2;

        static List<Case> AllCases()
        {
            var cases = new List<Case>();
            WarpCases(cases);
            DriverCases(cases);
            TextureCases(cases);
            MemoryCases(cases);
            OpCases(cases);
            SregCases(cases);
            AttributeCases(cases);
            ControlFlowCases(cases);
            cases.Add(new Case("ei.emitter_insts", e => e.Text = EmitterHelperDump()));
            return cases;
        }

        /// One fragment program (the common case).
        static Action<Env> Frag(Action<B> body, Spec s = null) => e => e.Out("", e.Make(V.Fragment, body, s).Translate());
        static Action<Env> Stage(V st, Action<B> body, Spec s = null) => e => e.Out("", e.Make(st, body, s).Translate());

        // ---- warp: the --warp-tests programs, on 128-wide (the default) and 32-wide subgroups ----

        static void WarpCases(List<Case> cases)
        {
            foreach (var (name, insts) in WarpTests.Programs())
            {
                foreach (int sub in new[] { 128, 32 })
                {
                    cases.Add(new Case($"warp.{name}" + (sub == 32 ? ".sub32" : ""), e =>
                    {
                        e.Host.SubgroupSize = sub;
                        e.Out("", e.Make(V.Fragment, b => b.L.AddRange(insts), new Spec { NoPrefix = true, FragmentImap = 0 }).Translate());
                    }));
                }
            }
        }

        // ---- drv: stage linking, VertexA/B, passthrough generators, transform feedback, alpha test, host answers ----

        static GpuGraphicsState State(InputTopology topo, AlphaTestOp alpha, float aref, bool a2c, bool vtd, bool depthMode, bool dsb, bool yneg)
        {
            Array32<AttributeType> attrs = default;
            attrs[1] = AttributeType.Sint; attrs[2] = AttributeType.Uint | AttributeType.Packed;
            Array8<AttributeType> fout = default;
            fout[1] = AttributeType.Sint;
            return new GpuGraphicsState(false, topo, true, TessPatchType.Quads, TessSpacing.FractionalOddSpacing, a2c, a2c, vtd, depthMode,
                false, 2.5f, alpha, aref, attrs, false, fout, dsb, yneg, true, false);
        }

        static void VsOut(B b)
        {
            b.A("AST", "", A(0x70), R(0)); b.A("AST", "", A(0x74), R(1)); b.A("AST", "", A(0x78), R(2)); b.A("AST", "", A(0x7c), R(3));
        }

        static void DriverCases(List<Case> cases)
        {
            Action<B> vsBasic = b => { b.A("ALD", "", R(5), A(0x80)); b.A("ALD", "", R(6), A(0x94)); b.A("ALD", "", R(7), A(0xa0)); b.A("FADD", "", R(0), R(5), R(6)); b.A("I2F", "", R(1), R(7));
                VsOut(b); b.A("AST", "", A(0x80), R(5)); b.A("AST", "", A(0x84), R(6)); b.A("AST", "", A(0x88), R(0)); b.A("AST", "", A(0x8c), R(1)); b.A("AST", "", A(0xa0), R(5)); b.A("AST", "", A(0xa8), R(6));
                b.A("AST", "", A(0x2c0), R(5)); b.A("AST", "", A(0x2c4), R(6)); };
            Action<B> vsLayer = b => { vsBasic(b); b.A("AST", "", A(0x64), R(4)); b.A("AST", "", A(0x68), R(4)); b.A("AST", "", A(0x6c), R(5)); };
            Action<B> vsFixed = b => { vsBasic(b); b.A("AST", "", A(0x280), R(5)); b.A("AST", "", A(0x300), R(6)); };
            Action<B> vsIdx = b => { b.A("IMAD", "SHL", R(6), R(4), I(4), R(RZ)); b.A("ALD", "", R(5), A(0x0, 6)); b.A("AST", "", A(0x80, 6), R(5)); VsOut(b); };
            Action<B> vsA = b => { b.A("ALD", "", R(5), A(0x80)); b.A("FADD", "", R(6), R(5), F(1f)); b.A("AST", "", A(0x80), R(6)); b.A("AST", "", A(0x94), R(5)); b.A("AST", "", A(0xc0), R(5)); };
            Action<B> vsB = b => { b.A("ALD", "", R(5), A(0x80)); b.A("ALD", "", R(6), A(0x94)); b.A("ALD", "", R(7), A(0xb0)); b.A("FADD", "", R(0), R(5), R(6)); b.A("FADD", "", R(1), R(7), R(6)); VsOut(b); b.A("AST", "", A(0x90), R(0)); };
            Action<B> fsBasic = b => { b.A("IPA", "PASS", R(5), A(0x80), R(RZ)); b.A("IPA", "PASS", R(6), A(0x94), R(RZ)); b.A("IPA", "PASS", R(7), A(0xbc), R(RZ));
                b.A("FMUL", "", R(0), R(5), R(6)); b.A("FADD", "", R(1), R(5), R(7)); b.A("MOV", "", R(2), R(6)); b.A("MOV", "", R(3), R(7)); b.A("MOV", "", R(5), R(7)); };
            Action<B> fsTfb = b => { b.A("IPA", "PASS", R(5), A(0x90), R(RZ)); b.A("IPA", "PASS", R(6), A(0x98), R(RZ)); b.A("FMUL", "", R(0), R(5), R(6)); b.A("MOV", "", R(3), R(6)); };
            Action<B> gsBody = b =>
            {
                b.A("MOV", "", R(10), I(0)); b.A("MOV", "", R(11), I(1)); b.A("MOV", "", R(12), I(2));
                for (int v = 0; v < 3; v++)
                {
                    int vr = 10 + v;
                    b.A("ALD", "", R(0), A(0x70), R(vr)); b.A("ALD", "", R(1), A(0x74), R(vr)); b.A("ALD", "", R(2), A(0x78), R(vr)); b.A("ALD", "", R(3), A(0x7c), R(vr));
                    b.A("ALD", "", R(5), A(0x80), R(vr));
                    VsOut(b); b.A("AST", "", A(0x80), R(5)); b.A("AST", "", A(0x64), R(vr));
                    b.A("OUT", "EMIT", R(14), R(RZ), R(14));
                }
                b.A("OUT", "CUT", R(RZ), R(14), R(RZ));
            };
            Action<B> gsPassBody = b => { b.A("AST", "", A(0x64), R(4)); };
            Action<B> tcsBody = b => { b.A("S2R", "", R(20), SR("SR_INVOCATIONID")); b.A("AST", "P", A(0x20), R(4)); b.A("AST", "P", A(0x30), R(4)); b.A("ALD", "", R(5), A(0x80), R(20)); b.A("AST", "", A(0x80), R(5)); b.A("AST", "", A(0x70), R(5)); };
            Action<B> tesBody = b => { b.A("ALD", "P", R(5), A(0x20)); b.A("ALD", "P", R(6), A(0x30)); b.A("ALD", "", R(7), A(0x2f0)); b.A("ALD", "", R(8), A(0x80), R(RZ)); b.A("FADD", "", R(0), R(5), R(7)); b.A("FADD", "", R(1), R(6), R(8)); VsOut(b); b.A("AST", "", A(0x80), R(0)); };

            // host / state setups: language, API, debug, state, host tfb, tfb on, gs passthrough, viewport mask, bgra, depth clip, layer and viewport index from VTG
            var variants = new (string tag, TargetLanguage lang, TargetApi api, bool debug, Func<GpuGraphicsState?> state, bool hostTfb, bool tfb, bool gsPass, bool vpMask, bool bgra, bool depthClip, bool layerVT, bool vpIdxVT)[] {
                ("d", TargetLanguage.Spirv, TargetApi.Vulkan, false, () => null, false, false, false, false, true, true, true, true),
                ("g", TargetLanguage.Glsl, TargetApi.Vulkan, false, () => null, false, false, false, false, true, true, true, true),
                ("o", TargetLanguage.Glsl, TargetApi.OpenGL, false, () => null, false, false, false, false, true, true, true, true),
                ("a", TargetLanguage.Spirv, TargetApi.Vulkan, false, () => State(InputTopology.Lines, AlphaTestOp.Less, 0.5f, true, true, true, true, true), true, true, false, true, false, false, false, false),
                ("b", TargetLanguage.Spirv, TargetApi.Vulkan, false, () => State(InputTopology.LinesAdjacency, AlphaTestOp.Never, 0f, false, false, true, false, false), false, true, true, false, false, true, true, false),
                ("c", TargetLanguage.Glsl, TargetApi.OpenGL, false, () => State(InputTopology.TrianglesAdjacency, AlphaTestOp.Equal, 1f, true, true, false, true, false), false, true, false, true, true, false, false, true),
                ("e", TargetLanguage.Spirv, TargetApi.Vulkan, true, () => State(InputTopology.Points, AlphaTestOp.GreaterOrEqual, 0.25f, false, true, true, false, false), true, true, false, false, false, true, false, false),
                ("f", TargetLanguage.Glsl, TargetApi.Vulkan, false, () => State(InputTopology.Triangles, AlphaTestOp.NotEqual, 0.75f, true, false, false, true, true), false, true, false, true, false, false, true, true),
                ("h", TargetLanguage.Spirv, TargetApi.OpenGL, false, () => State(InputTopology.Lines, AlphaTestOp.LessOrEqual, 0.1f, false, false, false, false, false), false, false, true, false, true, false, true, false),
                ("i", TargetLanguage.Spirv, TargetApi.Vulkan, false, () => State(InputTopology.Triangles, AlphaTestOp.Greater, 0.6f, false, true, true, true, false), false, true, false, true, false, false, true, true),
            };

            var scenarios = new List<(string name, Action<Env> run)>();
            void S(string n, Action<Env> f) => scenarios.Add((n, f));
            Spec VA() => new() { Flags = TranslationFlags.VertexA };

            foreach (var (vn, vb) in new[] { ("vsbasic", vsBasic), ("vslayer", vsLayer), ("vsfixed", vsFixed), ("vsidx", vsIdx) })
            {
                S(vn, e => e.Out("", e.Make(V.Vertex, vb).Translate()));
                S(vn + "_ac", e => e.Out("", e.Make(V.Vertex, vb).Translate(true)));
                S(vn + "_fs", e => { var v = e.Make(V.Vertex, vb); var f = e.Make(V.Fragment, fsBasic); v.SetNextStage(f); e.Out("v", v.Translate()); e.Out("f", f.Translate()); });
                S(vn + "_fsfix", e => { var v = e.Make(V.Vertex, vb); var f = e.Make(V.Fragment, b => { fsBasic(b); b.A("IPA", "PASS", R(8), A(0x280), R(RZ)); b.A("IPA", "PASS", R(9), A(0x300), R(RZ)); b.A("FADD", "", R(2), R(8), R(9)); }); v.SetNextStage(f); e.Out("v", v.Translate()); e.Out("f", f.Translate()); });
                S(vn + "_gsp", e => e.Out("p", e.Make(V.Vertex, vb).GenerateGeometryPassthrough()));
                S(vn + "_gspl", e => { var v = e.Make(V.Vertex, vb); v.SetLayerOutputAttribute(0x80 + 16 * 2 + 4); e.Out("p", v.GenerateGeometryPassthrough()); });
                S(vn + "_vpc", e => { var v = e.Make(V.Vertex, vb); e.Out("p", v.GenerateVertexPassthroughForCompute()); e.Out("c", v.Translate(true)); });
                S(vn + "_last", e => { var v = e.Make(V.Vertex, vb); var t = e.Make(V.TessellationControl, tcsBody); v.SetNextStage(t); v.SetLastInVertexPipeline(); e.Out("v", v.Translate()); });
            }
            S("vab", e => { var a = e.Make(V.Vertex, vsA, VA()); var b2 = e.Make(V.Vertex, vsB); e.Out("ab", b2.Translate(a)); });
            S("vab_fs", e => { var a = e.Make(V.Vertex, vsA, VA()); var b2 = e.Make(V.Vertex, vsB); var f = e.Make(V.Fragment, fsBasic); b2.SetNextStage(f); e.Out("ab", b2.Translate(a)); e.Out("f", f.Translate()); });
            S("vab_ac", e => { var a = e.Make(V.Vertex, vsA, VA()); var b2 = e.Make(V.Vertex, vsB); e.Out("ab", b2.Translate(a, true)); });
            S("va_only", e => e.Out("a", e.Make(V.Vertex, vsA, VA()).Translate()));
            foreach (var (fn, fb, dep, omap) in new[] { ("fsbasic", fsBasic, false, 15), ("fsdepth", fsBasic, true, 15), ("fsmrt", fsBasic, true, 0xf5f), ("fsnoalpha", fsBasic, false, 7), ("fstfb", fsTfb, false, 9) })
                S(fn, e => e.Out("", e.Make(V.Fragment, fb, new Spec { Depth = dep, Omap = omap }).Translate()));
            S("vs_tfb_fs", e => { var v = e.Make(V.Vertex, vsBasic); var f = e.Make(V.Fragment, fsTfb); v.SetNextStage(f); e.Out("v", v.Translate()); e.Out("f", f.Translate()); });
            S("gs", e => e.Out("", e.Make(V.Geometry, gsBody).Translate()));
            S("gs_ac", e => { var gs = e.Make(V.Geometry, gsBody); var v = e.Make(V.Vertex, vsBasic); gs.SetVertexOutputMapForGeometryAsCompute(v); e.Out("c", gs.Translate(true)); e.Out("p", gs.GenerateVertexPassthroughForCompute()); });
            S("gs_fs", e => { var v = e.Make(V.Vertex, vsBasic); var gs = e.Make(V.Geometry, gsBody); var f = e.Make(V.Fragment, fsBasic); v.SetNextStage(gs); gs.SetNextStage(f); e.Out("v", v.Translate()); e.Out("g", gs.Translate()); e.Out("f", f.Translate()); });
            S("gspass", e => e.Out("", e.Make(V.Geometry, gsPassBody, new Spec { GpPassthrough = true }).Translate()));
            S("gspass_link", e => { var v = e.Make(V.Vertex, vsBasic); var gs = e.Make(V.Geometry, gsPassBody, new Spec { GpPassthrough = true }); var f = e.Make(V.Fragment, fsBasic); v.SetNextStage(gs); gs.SetNextStage(f); e.Out("v", v.Translate()); e.Out("g", gs.Translate()); e.Out("f", f.Translate()); });
            S("gspass_ac", e => { var gs = e.Make(V.Geometry, gsPassBody, new Spec { GpPassthrough = true }); var v = e.Make(V.Vertex, vsLayer); gs.SetVertexOutputMapForGeometryAsCompute(v); e.Out("c", gs.Translate(true)); e.Out("p", gs.GenerateVertexPassthroughForCompute()); });
            S("tess", e => { var v = e.Make(V.Vertex, vsBasic); var t = e.Make(V.TessellationControl, tcsBody); var te = e.Make(V.TessellationEvaluation, tesBody); var f = e.Make(V.Fragment, fsBasic);
                v.SetNextStage(t); t.SetNextStage(te); te.SetNextStage(f); e.Out("v", v.Translate()); e.Out("t", t.Translate()); e.Out("e", te.Translate()); e.Out("f", f.Translate()); });
            S("tcs", e => e.Out("", e.Make(V.TessellationControl, tcsBody).Translate()));
            S("tes", e => e.Out("", e.Make(V.TessellationEvaluation, tesBody).Translate()));

            foreach (var (name, run) in scenarios)
            {
                foreach (var v in variants)
                {
                    cases.Add(new Case($"drv.{name}.{v.tag}", e =>
                    {
                        e.Lang = v.lang; e.Api = v.api;
                        if (v.debug) e.Flags |= TranslationFlags.DebugMode;
                        TestHost h = e.Host;
                        h.State = v.state(); h.HostTransformFeedback = v.hostTfb; h.TransformFeedback = v.tfb; h.GsPassthrough = v.gsPass; h.ViewportMask = v.vpMask;
                        h.Bgra = v.bgra; h.DepthClip = v.depthClip; h.LayerVertexTess = v.layerVT; h.ViewportIndexVertexTess = v.vpIdxVT;
                        h.TransformFeedbackLocations = new byte[4][] { new byte[] { 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0xff, 0x2a }, new byte[] { 0x24, 0x26, 0x27 }, Array.Empty<byte>(), new byte[] { 0xb0, 0xb1, 0xc5 } };
                        h.TransformFeedbackStride = 48;
                        run(e);
                    }));
                }
            }
        }
    }
}
