// SPDX-License-Identifier: MIT
// --self-tests programs, tex and mem groups: texture shapes, offsets (constant and not), gathers, queries and derivatives in
// fragment, vertex (also as compute) and compute stages under host answers that change the texture pass (unnormalized
// coordinates, gather bias precision, no snorm buffers, the vector indexing bug, no gather offsets, no separate samplers,
// buffer textures, formats, draw parameters); global memory forms the storage-buffer pass must find (c[0] bases, offsets,
// phis, spills to shared and local memory) and bindless handles the bindless passes must resolve.
using Nx.Shaders.Ampere;
using Ryujinx.Common.Memory;
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using V = Ryujinx.Graphics.Shader.ShaderStage;

namespace SpirvHarness
{
    static partial class SelfTests
    {
        // position and one user output
        static void VsOutT(B b)
        {
            b.A("AST","",A(0x70),R(0)); b.A("AST","",A(0x74),R(1)); b.A("AST","",A(0x78),R(2)); b.A("AST","",A(0x7c),R(3));
            b.A("AST","",A(0x88),R(2));
        }

        static void TextureCases(List<Case> cases)
        {
            var progs = new List<(string name, V stage, Action<B> emit)>();
            void Fs(string n, Action<B> e) => progs.Add((n, V.Fragment, e));
            void Vs(string n, Action<B> e) => progs.Add((n, V.Vertex, e));
            void Cs(string n, Action<B> e) => progs.Add((n, V.Compute, e));
            void Gs(string n, Action<B> e) => progs.Add((n, V.Geometry, e));

            // coordinates in R8.. (floats from the lane id), offsets in R12.. (lane id: not constant)
            Action<B> coords = b => { b.A("I2F","",R(8),R(4)); b.A("FMUL","",R(9),R(8),F(0.5f)); b.A("FMUL","",R(10),R(8),F(0.25f)); b.A("MOV","",R(11),R(4)); };
            var texShapes = new (string tag, Action<B> e)[] {
                ("tex2d", b => b.A("TEX","",R(2),R(0),R(8),I(TB),I(0x10),X("2D"),I(0xf))),
                ("texcube", b => b.A("TEX","",R(2),R(0),R(8),I(TB),I(0x10),X("CUBE"),I(0xf))),
                ("texarr", b => b.A("TEX","",R(2),R(0),R(8),I(TB),I(0x10),X("ARRAY_2D"),I(0xf))),
                ("tex3d", b => b.A("TEX","",R(2),R(0),R(8),I(TB),I(0x10),X("3D"),I(0xf))),
                ("tex1d", b => b.A("TEX","",R(2),R(0),R(8),I(TB),I(0x10),X("1D"),I(0x3))),
                ("texdc", b => b.A("TEX","DC",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0x1))),
                ("tex_aoffi_c", b => { b.A("MOV","",R(12),I(0x21)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tex_aoffi_v", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tex_aoffi_v1", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0x2)); }),
                ("tex_aoffi_ll", b => { b.A("MOV","",R(12),R(9)); b.A("MOV","",R(13),R(4)); b.A("TEX","LL.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tex_aoffi_lb", b => { b.A("MOV","",R(12),R(9)); b.A("MOV","",R(13),R(4)); b.A("TEX","LB.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tex_aoffi_lz", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","LZ.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tex_aoffi_dc", b => { b.A("MOV","",R(12),R(4)); b.A("MOV","",R(13),R(9)); b.A("TEX","DC.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0x1)); }),
                ("tex_aoffi_arr", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("ARRAY_2D"),I(0xf)); }),
                ("tex_aoffi_3d", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("3D"),I(0xf)); }),
                ("tex_aoffi_cube", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("CUBE"),I(0xf)); }),
                ("tld_aoffi_v", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("MOV","",R(12),R(4)); b.A("TLD","LZ.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld_aoffi_ll", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("MOV","",R(12),I(1)); b.A("MOV","",R(13),R(4)); b.A("TLD","LL.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld_ms", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("MOV","",R(12),R(4)); b.A("TLD","MS",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld_ms_aoffi", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("MOV","",R(12),R(4)); b.A("MOV","",R(13),I(1)); b.A("TLD","MS.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld2d", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("TLD","LZ",R(2),R(0),R(8),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld_buf", b => { b.A("MOV","",R(8),R(4)); b.A("TLD","",R(2),R(0),R(8),I(TB),I(0x10),X("1D"),I(0xf)); }),
                ("tld_buf2", b => { b.A("MOV","",R(8),R(4)); b.A("TLD","",R(2),R(0),R(8),I(TB),I(0x10),X("1D"),I(0x3)); b.A("FADD","",R(1),R(0),R(1)); }),
                ("tld4", b => b.A("TLD4","G",R(2),R(0),R(8),I(TB),I(0x10),X("2D"),I(0xf))),
                ("tld4_aoffi_v", b => { b.A("MOV","",R(12),R(4)); b.A("TLD4","R.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld4_aoffi_c", b => { b.A("MOV","",R(12),I(0x0103)); b.A("TLD4","A.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld4_dc", b => { b.A("MOV","",R(12),R(9)); b.A("TLD4","DC",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld4_dc_aoffi_v", b => { b.A("MOV","",R(12),R(4)); b.A("MOV","",R(13),R(9)); b.A("TLD4","DC.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("tld4_scr_arr", b => { b.A("MOV","",R(12),R(9)); b.A("TLD4","SCR.R",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("ARRAY_2D"),I(0xf)); }),
                ("tld4_scr_arr_aoffi", b => { b.A("MOV","",R(12),R(9)); b.A("MOV","",R(13),R(4)); b.A("TLD4","SCR.R.AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("ARRAY_2D"),I(0xf)); }),
                ("txd_aoffi", b => { b.A("MOV","",R(10),R(4)); b.A("MOV","",R(12),F(0.1f)); b.A("MOV","",R(13),F(0.2f)); b.A("MOV","",R(14),F(0.3f)); b.A("MOV","",R(15),F(0.4f)); b.A("TXD","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("txd_arr_aoffi", b => { b.A("MOV","",R(10),R(4)); b.A("MOV","",R(12),F(0.1f)); b.A("MOV","",R(13),F(0.2f)); b.A("MOV","",R(14),F(0.3f)); b.A("MOV","",R(15),F(0.4f)); b.A("TXD","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("ARRAY_2D"),I(0xf)); }),
                ("txd", b => { b.A("MOV","",R(12),F(0.1f)); b.A("MOV","",R(13),F(0.2f)); b.A("MOV","",R(14),F(0.3f)); b.A("MOV","",R(15),F(0.4f)); b.A("TXD","",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); }),
                ("pool_aoffi_v", b => { b.A("R2UR","",U(4),R(4)); b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),U(4),I(0),X("2D"),I(0xf)); }),
                ("pool_aoffi_ll", b => { b.A("R2UR","",U(4),R(4)); b.A("MOV","",R(12),R(9)); b.A("MOV","",R(13),R(4)); b.A("TEX","LL.AOFFI",R(2),R(0),R(8),R(12),U(4),I(0),X("2D"),I(0xf)); }),
                ("pool_tld_aoffi", b => { b.A("R2UR","",U(4),R(4)); b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("MOV","",R(12),R(4)); b.A("TLD","LZ.AOFFI",R(2),R(0),R(8),R(12),U(4),I(0),X("2D"),I(0xf)); }),
                ("pool_tex", b => { b.A("R2UR","",U(4),R(4)); b.A("TEX","",R(2),R(0),R(8),U(4),I(0),X("2D"),I(0xf)); }),
                ("pool_tld", b => { b.A("R2UR","",U(4),R(4)); b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("TLD","LZ",R(2),R(0),R(8),U(4),I(0),X("2D"),I(0xf)); }),
                ("cb_aoffi_v", b => { b.A("ULDC","",U(4),C(0,0x200)); b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),U(4),I(0),X("2D"),I(0xf)); }),
                ("cb_tex", b => { b.A("ULDC","",U(4),C(0,0x200)); b.A("TEX","",R(2),R(0),R(8),U(4),I(0),X("2D"),I(0xf)); }),
                ("gpr_aoffi_v", b => { b.A("MOV","",R(10),R(4)); b.A("MOV","",R(11),R(4)); b.Lo(0x361,"TEX","B.AOFFI",R(2),R(0),R(8),R(10),X("2D"),I(0xf)); }),
                ("txq", b => { b.A("MOV","",R(8),I(0)); b.Lo(0x0,"TXQ","",R(2),R(0),R(8),X("TEX_HEADER_DIMENSION"),I(TB),I(0x10),I(0xf)); }),
                ("txq_pool", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),I(0)); b.Lo(0x370,"TXQ","",R(2),R(0),R(8),X("TEX_HEADER_DIMENSION"),I(0x3)); }),
                ("two_tex", b => { b.A("MOV","",R(12),R(4)); b.A("TEX","AOFFI",R(2),R(0),R(8),R(12),I(TB),I(0x10),X("2D"),I(0xf)); b.A("TLD4","R",R(14),R(16),R(8),I(TB),I(0x20),X("2D"),I(0xf)); b.A("FADD","",R(0),R(0),R(16)); b.A("TLD","LZ",R(18),R(20),R(4),I(TB),I(0x30),X("1D"),I(0xf)); b.A("FADD","",R(1),R(1),R(20)); }),
            };
            foreach (var (tag, e) in texShapes)
            {
                Fs("fs_" + tag, b => { coords(b); e(b); });
                Vs("vs_" + tag, b => { coords(b); e(b); VsOutT(b); });
                Cs("cs_" + tag, b => { coords(b); e(b); });
            }

            // constant buffer vector indexing
            Fs("fs_ldc_idx", b => { b.A("IMAD","SHL",R(6),R(4),I(4),R(RZ)); b.A("LDC","",R(0),CI(1,0x10,6)); b.A("LDC","",R(1),CI(1,0x20,6)); });
            Fs("fs_ldc_idx64", b => { b.A("IMAD","SHL",R(6),R(4),I(8),R(RZ)); b.A("LDC","64",R(0),CI(1,0x10,6)); });
            Fs("fs_ldc_c0", b => { b.A("IMAD","SHL",R(6),R(4),I(4),R(RZ)); b.A("LDC","",R(0),CI(0,0x110,6)); b.A("LDC","",R(1),CI(3,0x0,6)); });
            Vs("vs_ldc_idx", b => { b.A("S2R","",R(4),SR("SR_LANEID")); b.A("IMAD","SHL",R(6),R(4),I(4),R(RZ)); b.A("LDC","",R(0),CI(1,0x10,6)); VsOutT(b); });
            // reciprocal of x + bias
            Fs("fs_rcp_bias", b => { b.A("I2F","",R(5),R(4)); b.A("FADD","",R(6),R(5),F(0.001f)); b.A("MUFU","RCP",R(0),R(6)); b.A("FADD","",R(7),R(5),R(5)); b.A("MUFU","RCP",R(1),R(7)); });

            // draw parameters
            Vs("vs_dp", b => { b.A("MOV","",R(5),C(0,0x640)); b.A("MOV","",R(6),C(0,0x644)); b.A("IADD3","",R(7),R(5),R(6),C(0,0x648)); b.A("I2F","",R(8),R(7)); b.A("AST","",A(0x80),R(8)); VsOutT(b); });
            Vs("vs_dp_one", b => { b.A("IADD3","",R(7),R(4),C(0,0x644),R(RZ)); b.A("I2F","",R(8),R(7)); b.A("AST","",A(0x80),R(8)); VsOutT(b); });
            Fs("fs_dp", b => { b.A("MOV","",R(5),C(0,0x640)); b.A("I2F","",R(0),R(5)); });

            // vertex inputs and outputs
            Action<B> vsAttrs = b =>
            {
                b.A("ALD","",R(0),A(0x80)); b.A("ALD","",R(1),A(0x94)); b.A("ALD","",R(2),A(0xa8)); b.A("ALD","",R(3),A(0xbc));
                b.A("ALD","",R(5),A(0xc0)); b.A("ALD","",R(6),A(0xd4)); b.A("ALD","",R(7),A(0xec)); b.A("ALD","",R(13),A(0xf8));
                b.A("ALD","",R(14),A(0x2fc)); b.A("ALD","",R(15),A(0x2f8));
                b.A("FADD","",R(0),R(0),R(5)); b.A("FADD","",R(1),R(1),R(6)); b.A("FADD","",R(2),R(2),R(7)); b.A("FADD","",R(3),R(3),R(13));
                b.A("I2F","",R(16),R(14)); b.A("I2F","",R(17),R(15));
                b.A("AST","",A(0x80),R(16)); b.A("AST","",A(0x84),R(17)); b.A("AST","",A(0x90),R(0));
                b.A("ALD","O",R(18),A(0x80)); b.A("FADD","",R(18),R(18),R(1)); b.A("AST","",A(0x94),R(18));
                b.A("AST","",A(0x2c0),R(1)); b.A("AST","",A(0x2c4),R(2));
            };
            Vs("vs_attrs", b => { vsAttrs(b); VsOutT(b); });
            Vs("vs_attrs_dp", b => { vsAttrs(b); b.A("MOV","",R(5),C(0,0x640)); b.A("MOV","",R(6),C(0,0x644)); b.A("IADD3","",R(7),R(5),R(6),C(0,0x648)); b.A("I2F","",R(8),R(7)); b.A("AST","",A(0xa0),R(8)); VsOutT(b); });
            Vs("vs_out_read", b => { b.A("AST","",A(0x70),R(4)); b.A("ALD","O",R(5),A(0x70)); b.A("ALD","O",R(6),A(0x7c)); b.A("FADD","",R(5),R(5),R(6)); b.A("AST","",A(0x80),R(5)); b.A("AST","",A(0x74),R(5)); b.A("AST","",A(0x78),R(5)); b.A("AST","",A(0x7c),R(5)); });
            Vs("vs_layer", b => { b.A("AST","",A(0x64),R(4)); b.A("AST","",A(0x68),R(4)); b.A("ALD","",R(5),A(0x60)); b.A("AST","",A(0x80),R(5)); VsOutT(b); });
            Vs("vs_attr_idx", b => { b.A("IMAD","SHL",R(6),R(4),I(4),R(RZ)); b.A("ALD","",R(5),A(0x0,6)); b.A("AST","",A(0x80),R(5)); VsOutT(b); });

            // shared memory (compute)
            Cs("cs_sts_small", b => { b.A("IMAD","SHL",R(6),R(4),I(2),R(RZ)); b.A("STS","U8",M(6),R(4)); b.A("STS","U16",M(6,2),R(4)); b.A("STS","S8",M(6,1),R(4)); b.A("STS","",M(6,4),R(4)); b.A("BAR","SYNC",I(0)); b.A("LDS","",R(0),M(6)); b.A("LDS","U8",R(1),M(6,1)); });
            Cs("cs_atoms", b => { b.A("IMAD","SHL",R(6),R(4),I(2),R(RZ)); b.A("ATOMS","MIN.S32",R(0),M(6),R(4)); b.A("ATOMS","MAX.S32",R(1),M(6,4),R(4)); b.A("ATOMS","MIN",R(2),M(6,8),R(4)); b.A("ATOMS","MAX.S32",R(RZ),M(6,12),R(4)); b.A("ATOMS","ADD",R(3),M(6,16),R(4)); });
            Cs("cs_shfl", b => { b.A("SHFL","IDX",P(1),R(0),R(4),I(0),I(0x1f)); b.A("SHFL","DOWN",P(2),R(1),R(4),I(1),I(0x1f)); b.A("SHFL","UP",P(3),R(2),R(4),I(1),I(0)); b.A("SHFL","BFLY",PT,R(3),R(4),I(1),I(0x1f)); });
            Cs("cs_ldc_idx", b => { b.A("IMAD","SHL",R(6),R(4),I(4),R(RZ)); b.A("LDC","",R(0),CI(1,0x10,6)); });

            // geometry
            Action<B> gsBody = b =>
            {
                b.A("MOV","",R(10),I(0)); b.A("MOV","",R(11),I(1)); b.A("MOV","",R(12),I(2));
                b.A("S2R","",R(20),SR("SR_INVOCATIONID")); b.A("ALD","",R(21),A(0x60));
                for (int v = 0; v < 3; v++)
                {
                    int vr = 10 + v;
                    b.A("ALD","",R(0),A(0x70),R(vr)); b.A("ALD","",R(1),A(0x74),R(vr)); b.A("ALD","",R(2),A(0x78),R(vr)); b.A("ALD","",R(3),A(0x7c),R(vr));
                    b.A("ALD","",R(5),A(0x80),R(vr)); b.A("ALD","",R(6),A(0x94),R(vr));
                    b.A("AST","",A(0x70),R(0)); b.A("AST","",A(0x74),R(1)); b.A("AST","",A(0x78),R(2)); b.A("AST","",A(0x7c),R(3));
                    b.A("AST","",A(0x80),R(5)); b.A("AST","",A(0x84),R(6)); b.A("AST","",A(0x88),R(20)); b.A("AST","",A(0x8c),R(21));
                    b.A("ALD","O",R(7),A(0x80)); b.A("FADD","",R(7),R(7),R(5)); b.A("AST","",A(0x90),R(7));
                    b.A("OUT","EMIT",R(14),R(RZ),R(14));
                }
                b.A("OUT","CUT",R(RZ),R(14),R(RZ));
            };
            Gs("gs_basic", gsBody);
            Gs("gs_layer", b => { b.A("ALD","",R(0),A(0x70),R(RZ)); b.A("AST","",A(0x70),R(0)); b.A("AST","",A(0x64),R(0)); b.A("AST","",A(0x2c0),R(0)); b.A("ALD","",R(1),A(0x2c0),R(RZ)); b.A("AST","",A(0x80),R(1)); b.A("OUT","EMIT",R(14),R(RZ),R(14)); b.A("OUT","EMIT_THEN_CUT",R(14),R(RZ),R(14)); });
            Gs("gs_empty", b => { b.A("OUT","EMIT",R(14),R(RZ),R(14)); b.A("OUT","CUT",R(RZ),R(14),R(RZ)); });

            // language, unnormalized coordinates, gather bias precision, no snorm buffer formats, vector indexing bug, no gather
            // offsets, no separate samplers, non-constant offsets supported, every sampler a buffer, format, draw parameters from built-ins, debug
            var variants = new (string tag, TargetLanguage lang, bool notNorm, int gatherBias, bool noSnorm, bool vecBug, bool noGatherOff, bool noSep, bool nonConstOk, bool buf, TextureFormat fmt, bool dpBuiltIns, bool debug)[] {
                ("d",  TargetLanguage.Spirv, false, 0, false, false, false, false, false, false, TextureFormat.R8G8B8A8Unorm, true,  false),
                ("h",  TargetLanguage.Spirv, true,  8, true,  true,  true,  false, false, false, TextureFormat.R8G8B8A8Snorm, false, false),
                ("h2", TargetLanguage.Spirv, true,  4, true,  false, false, true,  true,  true,  TextureFormat.R16Snorm, true,  false),
                ("hb", TargetLanguage.Spirv, false, 2, true,  true,  false, false, false, true,  TextureFormat.R16G16B16A16Snorm, true,  true),
                ("hn", TargetLanguage.Spirv, true,  0, true,  false, false, true,  false, true,  TextureFormat.R8Unorm, false, false),
                // the format and flag combinations of the former GLSL variants g and gd, as SPIR-V
                ("gv",  TargetLanguage.Spirv, true,  8, true,  true,  true,  false, false, true,  TextureFormat.R8G8Snorm, false, false),
                ("gdv", TargetLanguage.Spirv, false, 0, false, false, false, false, false, false, TextureFormat.R8G8B8A8Unorm, true,  false),
            };
            // vertex attribute formats for vertex-as-compute: 0 float, 1 packed, 2 packed rgb10a2 signed sint, 3 rgb10a2 signed
            // normalized (float), 4 sint, 5 uint, 6..7 float
            Array32<AttributeType> attrs = default;
            attrs[1] = AttributeType.Float | AttributeType.Packed;
            attrs[2] = AttributeType.Sint | AttributeType.Packed | AttributeType.PackedRgb10A2Signed;
            attrs[3] = AttributeType.Float | AttributeType.Packed | AttributeType.PackedRgb10A2Signed;
            attrs[4] = AttributeType.Sint;
            attrs[5] = AttributeType.Uint;
            Action<B> vsAttrsOut = b => { vsAttrs(b); VsOutT(b); };

            foreach (var (name, stage, emit) in progs)
            foreach (var v in variants)
            foreach (bool asCompute in stage is V.Vertex or V.Geometry ? new[] { false, true } : new[] { false })
            {
                cases.Add(new Case($"tex.{name}.{v.tag}" + (asCompute ? ".ac" : ""), e =>
                {
                    e.Lang = v.lang;
                    if (v.debug) e.Flags |= TranslationFlags.DebugMode;
                    TestHost h = e.Host;
                    h.NotNormalized = v.notNorm; h.GatherBiasPrecision = v.gatherBias; h.NoSnormBuffer = v.noSnorm; h.VectorIndexingBug = v.vecBug;
                    h.NoGatherOffsets = v.noGatherOff; h.NoSeparateSampler = v.noSep; h.NonConstantOffset = v.nonConstOk; h.SamplerBuffer = v.buf;
                    h.Format = v.fmt; h.AttributeTypes = attrs;
                    var spec = new Spec { DrawParametersFromBuiltIns = v.dpBuiltIns, FragmentImap = 0 };
                    var ctx = e.Make(stage, emit, spec);
                    if (asCompute && stage == V.Geometry) ctx.SetVertexOutputMapForGeometryAsCompute(e.Make(V.Vertex, vsAttrsOut, spec));
                    e.Out("", ctx.Translate(asCompute));
                }));
            }
        }

        static void MemoryCases(List<Case> cases)
        {
            var progs = new List<(string name, V stage, Action<B> emit)>();
            void F(string n, Action<B> e) => progs.Add((n, V.Fragment, e));
            void Cs(string n, Action<B> e) => progs.Add((n, V.Compute, e));
            void Base(B b, int r = 2, int off = 0x110) { b.A("MOV","",R(r),C(0,off)); b.A("MOV","",R(r+1),C(0,off+4)); }

            // ---- global memory ----
            F("ldg_c0", b => { Base(b); b.A("LDG","E",R(0),M(2)); });
            F("ldg_c0_off", b => { Base(b); b.A("LDG","E",R(0),M(2,8)); });
            F("ldg_idx", b => { b.A("IADD3","",R(6),R(4),R(4),R(RZ)); b.A("IADD3","",R(2),R(6),C(0,0x110),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2,0x10)); b.A("LDG","E",R(1),M(2)); });
            foreach (string s in new[]{"U8","S8","U16","S16"})
                F("ldg_"+s, b => { Base(b); b.A("LDG","E."+s,R(0),M(2)); b.A("LDG","E."+s,R(1),M(2,4)); });
            F("ldg_64", b => { Base(b); b.A("LDG","E.64",R(0),M(2,8)); });
            F("stg32", b => { Base(b); b.A("STG","E",M(2),R(4)); b.A("STG","E",M(2,4),R(4)); });
            foreach (string s in new[]{"U8","S16"})
                F("stg_"+s, b => { Base(b); b.A("STG","E."+s,M(2),R(4)); b.A("STG","E."+s,M(2,1),R(4)); });
            foreach (string op in new[]{"ADD","MIN.S32","MAX.S32","MIN","MAX","AND","OR","XOR","EXCH"})
                F("atomg_"+op.Replace('.','_'), b => { Base(b); b.A("ATOMG","E."+op+".STRONG.GPU",R(0),M(2),R(4)); });
            F("red_add", b => { Base(b); b.A("RED","E.ADD.STRONG.GPU",M(2),R(4)); });
            F("red_fadd", b => { Base(b); b.A("RED","E.ADD.F32.FTZ.RN.STRONG.GPU",M(2),R(4)); });
            F("atomg_fadd", b => { Base(b); b.A("ATOMG","E.ADD.F32.FTZ.RN.STRONG.GPU",R(0),M(2),R(4)); });
            // phi of two buffers
            foreach (var (n, acc) in new (string, Action<B>)[] {
                ("ld", b => b.A("LDG","E",R(0),M(2))), ("ldoff", b => b.A("LDG","E",R(0),M(2,8))),
                ("st", b => b.A("STG","E",M(2),R(4))), ("ldu8", b => b.A("LDG","E.U8",R(0),M(2))),
                ("stu16", b => b.A("STG","E.U16",M(2),R(4))), ("atom", b => b.A("ATOMG","E.ADD.STRONG.GPU",R(0),M(2),R(4))),
                ("atommin", b => b.A("ATOMG","E.MIN.S32.STRONG.GPU",R(0),M(2),R(4))),
                ("fadd", b => b.A("RED","E.ADD.F32.FTZ.RN.STRONG.GPU",M(2),R(4))),
                ("two", b => { b.A("LDG","E",R(0),M(2)); b.A("LDG","E",R(1),M(2,4)); b.A("STG","E",M(2),R(4)); b.A("STG","E",M(2,8),R(4)); }) })
            {
                F("multi_"+n, b => { b.G(0,false,"BRA","",L(b.N+4)); Base(b,2,0x120); b.A("BRA","",L(b.N+3)); Base(b,2,0x110); acc(b); });
                F("multi3_"+n, b => {
                    b.A("ISETP","LT.U32.AND",P(1),P(7),R(4),I(8),P(7));
                    b.G(0,false,"BRA","",L(b.N+4)); Base(b,2,0x130); b.A("BRA","",L(b.N+8));
                    b.G(1,false,"BRA","",L(b.N+4)); Base(b,2,0x120); b.A("BRA","",L(b.N+3)); Base(b,2,0x110); acc(b); });
            }
            F("multi_same", b => { b.G(0,false,"BRA","",L(b.N+4)); Base(b,2,0x110); b.A("BRA","",L(b.N+3)); Base(b,2,0x110); b.A("LDG","E",R(0),M(2)); });
            F("multi_odd", b => { b.G(0,false,"BRA","",L(b.N+4)); Base(b,2,0x124); b.A("BRA","",L(b.N+3)); Base(b,2,0x110); b.A("LDG","E",R(0),M(2)); });
            F("multi_loop", b => { Base(b,2,0x110); int top=b.N; b.A("LDG","E",R(0),M(2)); b.A("IADD3","",R(2),R(2),I(4),R(RZ)); b.A("IADD3","",R(4),R(4),I(1),R(RZ)); b.A("ISETP","LT.U32.AND",P(1),P(7),R(4),I(40),P(7)); b.G(1,false,"BRA","",L(top)); });
            F("unknown_ld", b => { b.A("MOV","",R(5),I(0)); b.A("LDG","E",R(0),M(4)); });
            F("unknown_st", b => { b.A("MOV","",R(5),I(0)); b.A("STG","E",M(4),R(4)); b.A("LDG","E.U8",R(1),M(4)); });
            F("cb1_plus_c0", b => { b.A("MOV","",R(6),C(1,0x10)); b.A("IADD3","",R(2),R(6),C(0,0x110),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2)); });
            F("c0_plus_cb1", b => { b.A("MOV","",R(6),C(0,0x110)); b.A("IADD3","",R(2),R(6),C(1,0x10),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2)); });
            F("c0_plus_c0", b => { b.A("MOV","",R(6),C(0,0x110)); b.A("IADD3","",R(2),R(6),C(0,0x120),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2)); });
            F("cb1_plus_cb2", b => { b.A("MOV","",R(6),C(1,0x10)); b.A("IADD3","",R(2),R(6),C(2,0x20),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2)); });
            F("cb1_plus_local", b => { b.A("IADD3","",R(2),R(4),C(1,0x10),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2,4)); });
            F("local_plus_local", b => { b.A("IADD3","",R(2),R(4),R(4),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2,4)); });
            // spills (compute: shared memory)
            Action<B> shBase = b => { b.A("S2R","",R(4),SR("SR_TID.X")); b.A("IADD3","",R(6),R(4),R(4),R(RZ)); Base(b); };
            Cs("spill_sh", b => { shBase(b); b.A("STS","",M(6,0x10),R(2)); b.A("STS","",M(6,0x14),R(3)); b.A("LDS","",R(8),M(6,0x10)); b.A("LDS","",R(9),M(6,0x14)); b.A("LDG","E",R(0),M(8)); b.A("LDG","E",R(1),M(8,8)); b.A("STG","E",M(8,4),R(0)); });
            Cs("spill_sh_noconst", b => { shBase(b); b.A("STS","",M(6),R(2)); b.A("LDS","",R(8),M(6)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); });
            Cs("spill_sh_off", b => { shBase(b); b.A("IADD3","",R(7),R(4),C(0,0x110),R(RZ)); b.A("STS","",M(6,0x10),R(7)); b.A("LDS","",R(8),M(6,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); b.A("LDG","E",R(1),M(8,4)); });
            Cs("spill_sh_conflict", b => { shBase(b); b.A("IADD3","",R(7),R(4),C(0,0x110),R(RZ)); b.A("STS","",M(6,0x10),R(2)); b.A("STS","",M(6,0x10),R(7)); b.A("LDS","",R(8),M(6,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); b.A("LDG","E.U8",R(1),M(8)); });
            Cs("spill_sh_same", b => { shBase(b); b.A("STS","",M(6,0x10),R(2)); b.A("STS","",M(6,0x10),R(2)); b.A("LDS","",R(8),M(6,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); });
            Cs("spill_sh_two", b => { shBase(b); b.A("MOV","",R(7),C(0,0x120)); b.A("STS","",M(6,0x10),R(2)); b.A("STS","",M(6,0x10),R(7)); b.A("LDS","",R(8),M(6,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); });
            Cs("spill_sh_cshift", b => { shBase(b); b.A("STS","",M(255,0x10),R(2)); b.A("LDS","",R(8),M(255,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); });
            Cs("spill_lm", b => { shBase(b); b.A("STL","",M(255,0x10),R(2)); b.A("LDL","",R(8),M(255,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); b.A("STL","",M(6,0x10),R(2)); b.A("LDL","",R(10),M(6,0x10)); b.A("LDG","E",R(1),M(10)); });
            Cs("cs_ldg_u8", b => { shBase(b); b.A("LDG","E.U8",R(0),M(2)); b.A("STG","E",M(2,4),R(0)); });

            // ---- bindless ----
            Action<B> tex = b => { b.A("MOV","",R(8),I(0)); b.A("MOV","",R(9),I(0)); b.A("TEX","",R(2),R(0),R(8),U(4),I(0),X("2D"),I(0xf)); };
            F("tex_cb", b => { b.A("ULDC","",U(4),C(0,0x200)); tex(b); });
            F("tex_cb3", b => { b.A("ULDC","",U(4),C(3,0x200)); tex(b); });
            F("tex_or", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(12),R(10),R(11),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_masked", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(13),R(10),I(0xfffff),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(14),R(11),I(0xfff00000),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(12),R(13),R(14),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_masked_swap", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(13),R(10),I(0xfffff),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(14),R(11),I(0xfff00000),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(12),R(14),R(13),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_masked_bad", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(13),R(10),I(0xffff),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(14),R(11),I(0xfff00000),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(12),R(14),R(13),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_masked_cbcb", b => { b.A("MOV","",R(10),C(1,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(13),R(10),C(0,0x208),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(14),R(11),C(1,0x20c),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(12),R(14),R(13),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_shift", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("SHF","L.U32",R(13),R(11),I(0x14),R(RZ)); b.A("LOP3","LUT",R(12),R(10),R(13),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_shift_swap", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("SHF","L.U32",R(13),R(11),I(0x14),R(RZ)); b.A("LOP3","LUT",R(12),R(13),R(10),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_shift_bad", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("SHF","L.U32",R(13),R(11),I(0x10),R(RZ)); b.A("LOP3","LUT",R(12),R(10),R(13),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_constsampler", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("LOP3","LUT",R(12),R(10),I(0x300000),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_constsampler_swap", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("LOP3","LUT",R(12),I(0x300000),R(10),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_constbad", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("LOP3","LUT",R(12),R(10),I(0x300001),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_pool", b => { b.A("R2UR","",U(4),R(4)); tex(b); });
            F("tex_pool_or", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("LOP3","LUT",R(12),R(10),R(4),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_phi", b => { b.G(0,false,"BRA","",L(b.N+3)); b.A("ULDC","",U(4),C(0,0x200)); b.A("BRA","",L(b.N+2)); b.A("ULDC","",U(4),C(0,0x208)); tex(b); });
            F("tex_phi_or", b => { b.G(0,false,"BRA","",L(b.N+6)); b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(12),R(10),R(11),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); b.A("BRA","",L(b.N+5)); b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(12),R(10),R(11),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_phi_or_diff", b => { b.G(0,false,"BRA","",L(b.N+6)); b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(12),R(10),R(11),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); b.A("BRA","",L(b.N+5)); b.A("MOV","",R(10),C(0,0x210)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(12),R(10),R(11),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tld_buf", b => { b.A("ULDC","",U(4),C(0,0x200)); b.A("MOV","",R(8),R(4)); b.A("TLD","",R(2),R(0),R(8),U(4),I(0),X("1D"),I(0xf)); });
            F("tld_buf_pool", b => { b.A("R2UR","",U(4),R(4)); b.A("MOV","",R(8),R(4)); b.A("TLD","",R(2),R(0),R(8),U(4),I(0),X("1D"),I(0xf)); });
            F("tld_2d", b => { b.A("ULDC","",U(4),C(0,0x200)); b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),R(4)); b.A("TLD","LZ",R(2),R(0),R(8),U(4),I(0),X("2D"),I(0xf)); });
            F("tex_1d", b => { b.A("ULDC","",U(4),C(0,0x200)); b.A("MOV","",R(8),I(0)); b.A("TEX","",R(2),R(0),R(8),U(4),I(0),X("1D"),I(0xf)); });
            F("txq_cb", b => { b.A("MOV","",R(8),C(0,0x200)); b.A("MOV","",R(9),I(0)); b.Lo(0x370,"TXQ","",R(2),R(0),R(8),X("TEX_HEADER_DIMENSION"),I(0xf)); });
            F("txq_pool", b => { b.A("MOV","",R(8),R(4)); b.A("MOV","",R(9),I(0)); b.Lo(0x370,"TXQ","",R(2),R(0),R(8),X("TEX_HEADER_DIMENSION"),I(0x3)); });
            F("txq_or", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(8),R(10),R(11),R(RZ),I(0xfc)); b.A("MOV","",R(9),I(0)); b.Lo(0x370,"TXQ","",R(2),R(0),R(8),X("TEX_HEADER_DIMENSION"),I(0xf)); });
            F("tex_gpr", b => { b.A("MOV","",R(8),I(0)); b.A("MOV","",R(9),I(0)); b.A("MOV","",R(10),C(0,0x200)); b.Lo(0x361,"TEX","B",R(2),R(0),R(8),R(10),X("2D"),I(0xf)); });
            F("tex_ogl", b => { b.A("IADD3","",R(6),R(4),R(4),R(RZ)); b.A("LDC","",R(10),CI(2,0x10,6)); b.A("R2UR","",U(4),R(10)); tex(b); });
            F("tex_ldc_idx", b => { b.A("IADD3","",R(6),R(4),R(4),R(RZ)); b.A("LDC","",R(10),CI(0,0x10,6)); b.A("R2UR","",U(4),R(10)); tex(b); });
            F("tex_two", b => { b.A("ULDC","",U(4),C(0,0x200)); tex(b); b.A("R2UR","",U(4),R(4)); b.A("MOV","",R(8),I(0)); b.A("MOV","",R(9),I(0)); b.A("TEX","",R(10),R(12),R(8),U(4),I(0),X("2D"),I(0xf)); b.A("FADD","",R(0),R(0),R(12)); });

            F("many_ld", b => { for (int k = 0; k < 40; k++) { Base(b, 6, 0x110 + k * 0x10); b.A("LDG","E",R(5),M(6)); b.A("IADD3","",R(0),R(0),R(5),R(RZ)); } });
            F("many_st", b => { for (int k = 0; k < 40; k++) { Base(b, 6, 0x110 + k * 0x10); b.A("STG","E",M(6),R(4)); } b.A("MOV","",R(6),C(0,0x110)); b.A("MOV","",R(7),C(0,0x114)); b.A("LDG","E",R(0),M(6)); });
            F("many_u8", b => { for (int k = 0; k < 40; k++) { Base(b, 6, 0x110 + k * 0x10); b.A("LDG","E.U8",R(k % 4),M(6)); b.A("STG","E.U8",M(6),R(4)); } });
            F("many_multi", b => { for (int k = 0; k < 34; k++) { Base(b, 6, 0x110 + k * 0x10); b.A("LDG","E",R(5),M(6)); b.A("IADD3","",R(1),R(1),R(5),R(RZ)); } b.G(0,false,"BRA","",L(b.N+4)); Base(b,2,0x600); b.A("BRA","",L(b.N+3)); Base(b,2,0x610); b.A("LDG","E",R(0),M(2)); b.A("STG","E",M(2),R(4)); });
            F("tex_pool_or2", b => { b.A("IADD3","",R(6),R(4),R(4),R(RZ)); b.A("LOP3","LUT",R(12),R(4),R(6),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_const", b => { b.A("MOV","",R(10),I(0x123)); b.A("R2UR","",U(4),R(10)); tex(b); });
            F("tex_masked_constfirst", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(13),I(0xfffff),R(10),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(14),I(0xfff00000),R(11),R(RZ),I(0xc0)); b.A("LOP3","LUT",R(12),R(13),R(14),R(RZ),I(0xfc)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_shuffle", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("SHFL","IDX",P(1),R(12),R(10),I(0),I(0x1f)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_shuffle_or", b => { b.A("MOV","",R(10),C(0,0x200)); b.A("MOV","",R(11),C(0,0x204)); b.A("LOP3","LUT",R(13),R(10),R(11),R(RZ),I(0xfc)); b.A("SHFL","IDX",P(1),R(12),R(13),I(0),I(0x1f)); b.A("R2UR","",U(4),R(12)); tex(b); });
            F("tex_fail_then", b => { b.A("R2UR","",U(4),R(4)); tex(b); b.A("ULDC","",U(4),C(0,0x200)); b.A("TEX","",R(10),R(12),R(8),U(4),I(0),X("2D"),I(0xf)); b.A("FADD","",R(0),R(0),R(12)); });
            F("lm_frag", b => { Base(b); b.A("STL","",M(255,0x10),R(2)); b.A("LDL","",R(8),M(255,0x10)); b.A("MOV","",R(9),C(0,0x114)); b.A("LDG","E",R(0),M(8)); });

            F("cb1reg_plus_local", b => { b.A("MOV","",R(6),C(1,0x10)); b.A("IADD3","",R(2),R(6),R(4),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2)); });
            F("c0reg_plus_local", b => { b.A("MOV","",R(6),C(0,0x110)); b.A("IADD3","",R(2),R(6),R(4),R(RZ)); b.A("MOV","",R(3),C(0,0x114)); b.A("LDG","E",R(0),M(2)); b.A("LDG","E",R(1),M(2,12)); });
            F("phi_undef", b => { b.G(0,false,"BRA","",L(b.N+3)); b.A("MOV","",R(20),C(0,0x110)); b.A("MOV","",R(21),C(0,0x114)); b.A("LDG","E",R(0),M(20,8)); b.A("LDG","E",R(1),M(20)); b.A("LDG","E.U8",R(2),M(20,4)); });
            F("phi_undef_sum", b => { b.G(0,false,"BRA","",L(b.N+3)); b.A("IADD3","",R(20),R(4),C(0,0x110),R(RZ)); b.A("MOV","",R(21),C(0,0x114)); b.A("LDG","E",R(0),M(20,8)); });

            // language and API, unaligned storage buffers, no separate samplers, every sampler 1D
            var variants = new (string tag, TargetLanguage lang, TargetApi api, bool unal, bool nosep, bool s1d)[] {
                ("spv", TargetLanguage.Spirv, TargetApi.Vulkan, false, false, false),
                ("unal", TargetLanguage.Spirv, TargetApi.Vulkan, true, false, false),
                ("nosep", TargetLanguage.Spirv, TargetApi.Vulkan, false, true, false),
                ("s1d", TargetLanguage.Spirv, TargetApi.Vulkan, false, false, true),
                ("spvgl", TargetLanguage.Spirv, TargetApi.OpenGL, false, false, false), // the former GLSL variant ogl's API, as SPIR-V
            };
            foreach (var (name, stage, emit) in progs)
            foreach (var v in variants)
            {
                cases.Add(new Case($"mem.{name}.{v.tag}", e =>
                {
                    e.Lang = v.lang; e.Api = v.api;
                    e.Host.UnalignedStorage = v.unal; e.Host.NoSeparateSampler = v.nosep; e.Host.Sampler1D = v.s1d;
                    e.Out("", e.Make(stage, emit, new Spec { FragmentImap = 0 }).Translate());
                }));
            }
        }
    }
}
