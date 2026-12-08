// SPDX-License-Identifier: MIT
// --self-tests <out dir> [--update] [--expected <tsv>] [option set flags]: the committed check of the translator on Ampere input.
//
// Synthetic programs (SassInst lists written in this file and SelfTestPrograms.cs, our own encodings; nothing from any game) go
// through the Ampere front end and the whole translator under the seven option sets of the former sample-corpus check (none,
// --no-float64, --host moltenvk, --no-divergent-barriers, --debug-mode, --native-iabs, all combined). Each program's result (every
// SPIR-V module it produced, the program info, the accessor's messages and draw-time queries, the unsupported forms,
// or the exception's type and message) is hashed with sha256 and compared with selftests_expected.tsv (program, option set, hash).
// With no option flag all seven sets run; with flags only that set. --update rewrites the expectations of the sets that ran from
// this build (review the diff: every changed line is a translator output that changed). Outputs go to <out dir>/<set>/.
// --fmz (TranslationFlags.Fmz, off by default) is not one of the seven: with it the run is a "custom" set with no expectations.
// --fmz-check runs every program under the default set without and with --fmz and fails unless --fmz changes exactly the
// programs that have an FMZ instruction (the op.fmz_* programs).
//
// The programs reach every case of AmpereEmit's dispatch (and the attribute and system register emitters in every
// stage), the driver paths of translate/ (stage linking, VertexA/B, the generated passthrough shaders, transform feedback, alpha
// test, host answers), the texture, memory and bindless passes, and the warp programs of --warp-tests.
using Nx.Shaders.Ampere;
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Threading.Tasks;
using O = Nx.Shaders.Ampere.Operand;

namespace SpirvHarness
{
    /// Host and draw-time answers of one self-test translation. The defaults are StaticGpuAccessor's (or the interface's where it
    /// has none), so a program with a default TestHost translates as the harness translates a block.
    sealed class TestHost
    {
        public GpuGraphicsState? State;              // whole graphics state; null: StaticGpuAccessor's default with AttributeTypes
        public Array32<AttributeType> AttributeTypes;
        public bool GsPassthrough, HostTransformFeedback, ViewportMask, NonConstantOffset, TransformFeedback, VectorIndexingBug;
        public bool NoSnormBuffer, NoGatherOffsets, NoSeparateSampler, UnalignedStorage, Sampler1D, SamplerBuffer, NotNormalized;
        public bool Bgra = true, DepthClip = true, LayerVertexTess = true, ViewportIndexVertexTess = true;
        public int SubgroupSize = 128, GatherBiasPrecision, ExtraSet = -1, TransformFeedbackStride;
        public byte[][] TransformFeedbackLocations;
        public TextureFormat Format = TextureFormat.R8G8B8A8Unorm;
    }

    /// StaticGpuAccessor with the TestHost answers (re-implements the interface members a TestHost changes).
    sealed class SelfTestGpuAccessor : StaticGpuAccessor, IGpuAccessor
    {
        readonly TestHost _h;

        public SelfTestGpuAccessor(byte[] code, int constOff, int constSize, ShaderStage stage, TestHost host) : base(code, constOff, constSize, stage, null)
        {
            _h = host;
        }

        public new GpuGraphicsState QueryGraphicsState() => _h.State ?? new GpuGraphicsState(
            false, InputTopology.Triangles, false, TessPatchType.Triangles, TessSpacing.EqualSpacing, false, false, false, false, false, 1f,
            AlphaTestOp.Always, 0f, _h.AttributeTypes, false, default, false, false, true, false);
        public new bool QueryHostSupportsGeometryShaderPassthrough() => _h.GsPassthrough;
        public new bool QueryHostSupportsTransformFeedback() => _h.HostTransformFeedback;
        public new bool QueryHostSupportsViewportMask() => _h.ViewportMask;
        public new bool QueryHostSupportsNonConstantTextureOffset() => _h.NonConstantOffset;
        public new int QueryHostSubgroupSize() => _h.SubgroupSize;
        public new bool QueryHasUnalignedStorageBuffer() { base.QueryHasUnalignedStorageBuffer(); return _h.UnalignedStorage; }
        public new bool QueryTextureCoordNormalized(int handle, int cbufSlot = -1) { base.QueryTextureCoordNormalized(handle, cbufSlot); return !_h.NotNormalized; }
        public new TextureFormat QueryTextureFormat(int handle, int cbufSlot = -1) { base.QueryTextureFormat(handle, cbufSlot); return _h.Format; }
        public new SamplerType QuerySamplerType(int handle, int cbufSlot = -1)
        {
            SamplerType t = base.QuerySamplerType(handle, cbufSlot);
            return _h.Sampler1D ? SamplerType.Texture1D : _h.SamplerBuffer ? SamplerType.TextureBuffer : t;
        }
        public bool QueryHostSupportsBgraFormat() => _h.Bgra;
        public bool QueryHostSupportsDepthClipControl() => _h.DepthClip;
        public bool QueryHostSupportsLayerVertexTessellation() => _h.LayerVertexTess;
        public bool QueryHostSupportsViewportIndexVertexTessellation() => _h.ViewportIndexVertexTess;
        public bool QueryTransformFeedbackEnabled() => _h.TransformFeedback;
        public ReadOnlySpan<byte> QueryTransformFeedbackVaryingLocations(int bufferIndex) =>
            _h.TransformFeedbackLocations == null ? ReadOnlySpan<byte>.Empty : _h.TransformFeedbackLocations[bufferIndex];
        public int QueryTransformFeedbackStride(int bufferIndex) => _h.TransformFeedbackStride;
        public int QueryHostGatherBiasPrecision() => _h.GatherBiasPrecision;
        public bool QueryHostHasVectorIndexingBug() => _h.VectorIndexingBug;
        public bool QueryHostSupportsSnormBufferTextureFormat() => !_h.NoSnormBuffer;
        public bool QueryHostSupportsTextureGatherOffsets() => !_h.NoGatherOffsets;
        public bool QueryHostSupportsSeparateSampler() => !_h.NoSeparateSampler;
        public int CreateExtraSet() => _h.ExtraSet;
    }

    /// A program under construction: instruction k is at address k * 0x10.
    sealed class B
    {
        public readonly List<SassInst> L = new();
        public int N => L.Count;
        public B A(string op, string mods, params O[] ops) => X(7, false, false, 0, 0, op, mods, ops);
        /// Guarded by @Pn (@!Pn with neg).
        public B G(int pred, bool neg, string op, string mods, params O[] ops) => X(pred, neg, false, 0, 0, op, mods, ops);
        /// With the low instruction word (forms told apart by opcode bits: bindless TEX 0x361, FSWZADD's ops in bits 32..39).
        public B Lo(ulong lo, string op, string mods, params O[] ops) => X(7, false, false, lo, 0, op, mods, ops);
        /// With the high instruction word (IADD3's carry-out predicates in bits 17..19 and 20..22).
        public B Hi(ulong hi, string op, string mods, params O[] ops) => X(7, false, false, 0, hi, op, mods, ops);
        public B X(int pred, bool neg, bool uniform, ulong lo, ulong hi, string op, string mods, params O[] ops)
        {
            L.Add(new SassInst(L.Count * 16, lo, hi, pred, neg, uniform, op, mods.Split('.', StringSplitOptions.RemoveEmptyEntries), ops, 1, 0));
            return this;
        }
    }

    /// How a program's header and context are set up (defaults: the stage's usual header).
    sealed class Spec
    {
        public bool GpPassthrough, Depth, NoPrefix, Cuda, DrawParametersFromBuiltIns;
        public int Omap = 15, LocalMemory;
        public byte FragmentImap = 0xaa;
        public uint[] Constants;                     // c[1] (the block's constant data)
        public Dictionary<int, int[]> IndirectTargets;
        public TranslationFlags Flags;               // added to the option set's
    }

    /// One self-test run: where its translations go and what they produced.
    sealed class Env
    {
        public TargetApi Api = TargetApi.Vulkan;
        public TranslationFlags Flags;
        public TestHost Host = new();
        public readonly List<StaticGpuAccessor> Gpus = new();
        public readonly List<AmpereProgram> Programs = new();
        public readonly List<(string Part, ShaderProgram Sp)> Outputs = new();
        public string Text;                          // a run that produces text instead of shaders (the emitter helper dump)

        public static O R(int n) => new(OperandKind.Reg, Reg: n);

        /// The program: R0-R3 = 0, R4 = lane id, P0 = lane < 16 (unless Spec.NoPrefix), the body, EXIT; compute programs also store
        /// R0-R3 to the global address in c[0][0x300].
        public TranslatorContext Make(ShaderStage st, Action<B> body, Spec s = null)
        {
            s ??= new Spec();
            var b = new B();
            if (!s.NoPrefix)
            {
                for (int r = 0; r < 4; r++) b.A("MOV", "", R(r), new O(OperandKind.Imm, ImmBits: 0));
                b.A("S2R", "", R(4), new O(OperandKind.Special, Text: "SR_LANEID"));
                b.A("ISETP", "LT.U32.AND", new O(OperandKind.Pred, Reg: 0), new O(OperandKind.Pred, Reg: 7), R(4), new O(OperandKind.Imm, ImmBits: 16), new O(OperandKind.Pred, Reg: 7));
            }
            body(b);
            if (!s.NoPrefix)
            {
                if (st == ShaderStage.Compute)
                {
                    b.A("MOV", "", R(20), new O(OperandKind.CBuf, Bank: 0, Offset: 0x300));
                    b.A("MOV", "", R(21), new O(OperandKind.CBuf, Bank: 0, Offset: 0x304));
                    for (int r = 0; r < 4; r++) b.A("STG", "E", new O(OperandKind.Mem, Reg: 20, Offset: r * 4), R(r));
                }
                b.A("EXIT", "");
            }
            byte[] header = Header(st, s, out int constOff);
            var gpu = new SelfTestGpuAccessor(header, constOff, (s.Constants?.Length ?? 0) * 4, st, Host) { DrawParametersFromBuiltIns = s.DrawParametersFromBuiltIns };
            if (st == ShaderStage.Compute) gpu.SetCompute(64, 1, 1, 1024);
            lock (Gpus) Gpus.Add(gpu);
            TranslationFlags flags = Flags | s.Flags | (st == ShaderStage.Compute ? TranslationFlags.Compute : TranslationFlags.None);
            var ctx = AmpereTranslator.CreateContext(gpu, new TranslationOptions(TargetLanguage.Spirv, Api, flags), b.L, out var program, s.IndirectTargets, s.Cuda);
            lock (Programs) Programs.Add(program);
            return ctx;
        }

        /// SPH (graphics) plus the constant data after it. Vertex, tessellation and geometry: generic inputs and outputs 0..7 used;
        /// fragment: generic inputs 0..3 with s.FragmentImap, render targets s.Omap, depth when s.Depth.
        static byte[] Header(ShaderStage st, Spec s, out int constOff)
        {
            constOff = 0x100;
            byte[] header = new byte[0x100 + (s.Constants?.Length ?? 0) * 4];
            if (s.Constants != null) for (int k = 0; k < s.Constants.Length; k++) BitConverter.GetBytes(s.Constants[k]).CopyTo(header, 0x100 + k * 4);
            if (st == ShaderStage.Compute) return header;
            int sph = st switch { ShaderStage.Fragment => 5, ShaderStage.Vertex => 1, ShaderStage.Geometry => 4, ShaderStage.TessellationControl => 2, ShaderStage.TessellationEvaluation => 3, _ => 5 };
            BitConverter.GetBytes((uint)sph << 10 | (s.GpPassthrough ? 1u << 24 : 0)).CopyTo(header, 0);
            BitConverter.GetBytes((uint)s.LocalMemory).CopyTo(header, 4);
            if (st == ShaderStage.Geometry)
            {
                BitConverter.GetBytes(1u << 24).CopyTo(header, 8);       // one thread per input primitive
                BitConverter.GetBytes(7u << 24).CopyTo(header, 12);      // triangle strip
                BitConverter.GetBytes(6u).CopyTo(header, 16);            // at most 6 vertices
            }
            if (st == ShaderStage.TessellationControl) BitConverter.GetBytes(4u).CopyTo(header, 16);
            if (st == ShaderStage.Fragment)
            {
                BitConverter.GetBytes((uint)s.Omap).CopyTo(header, 18 * 4);
                if (s.Depth) BitConverter.GetBytes(2u).CopyTo(header, 19 * 4);
                for (int k = 0; k < 4; k++) header[6 * 4 + k] = s.FragmentImap;
            }
            else
            {
                for (int k = 0; k < 8; k++) { header[6 * 4 + k] = 0xff; header[0x30 + k] = 0xff; }
            }
            return header;
        }

        public void Out(string part, ShaderProgram sp) { lock (Outputs) Outputs.Add((part, sp)); }
    }

    static partial class SelfTests
    {
        sealed record Case(string Name, Action<Env> Run);

        static readonly (string Name, string[] Args)[] OptionSets =
        {
            ("none", new string[0]),
            ("no-float64", new[] { "--no-float64" }),
            ("host-moltenvk", new[] { "--host", "moltenvk" }),
            ("no-divergent-barriers", new[] { "--no-divergent-barriers" }),
            ("debug-mode", new[] { "--debug-mode" }),
            ("native-iabs", new[] { "--native-iabs" }),
            ("all", new[] { "--no-float64", "--host", "moltenvk", "--no-divergent-barriers", "--debug-mode", "--native-iabs" }),
        };

        static void Apply(string[] a)
        {
            StaticGpuAccessor.DesktopHost = !(a.Contains("--host") && a[Array.IndexOf(a, "--host") + 1] == "moltenvk");
            StaticGpuAccessor.NoFloat64 = a.Contains("--no-float64");
            StaticGpuAccessor.NoDivergentBarriers = a.Contains("--no-divergent-barriers");
            AmpereTranslator.NativeIAbs = a.Contains("--native-iabs");
        }

        public static int Run(string[] args)
        {
            string outDir = args[1];
            bool update = args.Contains("--update");
            string expectedPath = OptValue(args, "--expected") ?? FindExpected();
            string only = OptValue(args, "--only");
            // the option set named by the flags given, or all seven
            if (args.Contains("--fmz-check")) return FmzCheck(outDir, only);
            string[] given = args.Where(a => a is "--no-float64" or "--no-divergent-barriers" or "--debug-mode" or "--native-iabs" or "--fmz").ToArray();
            if (OptValue(args, "--host") is string host) given = given.Append("--host").Append(host).ToArray();
            var sets = given.Length == 0 ? OptionSets.ToList()
                : OptionSets.Where(o => Same(o.Args, given)).DefaultIfEmpty((Name: "custom", Args: given)).ToList();

            List<Case> cases = AllCases();
            if (only != null) cases = cases.Where(c => c.Name.Contains(only)).ToList();
            if (cases.Select(c => c.Name).Distinct().Count() != cases.Count)
                throw new InvalidOperationException("duplicate self-test names: " + string.Join(", ", cases.GroupBy(c => c.Name).Where(g => g.Count() > 1).Select(g => g.Key)));

            var expected = new Dictionary<(string, string), string>();
            if (expectedPath != null && File.Exists(expectedPath))
            {
                foreach (string line in File.ReadAllLines(expectedPath))
                {
                    if (line.Length == 0 || line[0] == '#') continue;
                    string[] f = line.Split('\t');
                    if (f.Length == 3) expected[(f[0], f[1])] = f[2];
                }
            }

            Stopwatch sw = Stopwatch.StartNew();
            var actual = new Dictionary<(string, string), string>();
            int pass = 0, fail = 0, added = 0;
            var failures = new List<string>();
            bool savedHost = StaticGpuAccessor.DesktopHost, savedF64 = StaticGpuAccessor.NoFloat64, savedBar = StaticGpuAccessor.NoDivergentBarriers, savedAbs = AmpereTranslator.NativeIAbs;
            try
            {
                foreach (var (setName, setArgs) in sets)
                {
                    Apply(setArgs);
                    TranslationFlags setFlags = SetFlags(setArgs);
                    string dir = Path.Combine(outDir, setName);
                    Directory.CreateDirectory(dir);
                    var hashes = new string[cases.Count];
                    Parallel.For(0, cases.Count, new ParallelOptions { MaxDegreeOfParallelism = Environment.ProcessorCount }, k =>
                    {
                        hashes[k] = RunCase(cases[k], setFlags, dir, out _);
                    });
                    for (int k = 0; k < cases.Count; k++)
                    {
                        var key = (cases[k].Name, setName);
                        actual[key] = hashes[k];
                        if (!expected.TryGetValue(key, out string want)) added++;
                        else if (want == hashes[k]) pass++;
                        else { fail++; failures.Add($"{setName} {cases[k].Name}"); }
                    }
                }
            }
            finally
            {
                StaticGpuAccessor.DesktopHost = savedHost; StaticGpuAccessor.NoFloat64 = savedF64; StaticGpuAccessor.NoDivergentBarriers = savedBar; AmpereTranslator.NativeIAbs = savedAbs;
            }
            // expectations for the sets that ran that no program produced (a program renamed or removed)
            var ranSets = sets.Select(s => s.Name).ToHashSet();
            var missing = only != null ? new List<(string, string)>() : expected.Keys.Where(k => ranSets.Contains(k.Item2) && !actual.ContainsKey(k)).ToList();
            double secs = sw.Elapsed.TotalSeconds;

            foreach (string f in failures.Take(40)) Console.WriteLine($"FAIL {f}");
            if (failures.Count > 40) Console.WriteLine($"... {failures.Count - 40} more failures");
            foreach (var (n, s) in missing.Take(20)) Console.WriteLine($"MISSING {s} {n}");
            Console.WriteLine($"self-tests: {pass} pass, {fail} fail, {added} without expectation, {missing.Count} expected but not run " +
                              $"({cases.Count} programs x {sets.Count} option sets, {secs:F1} s; outputs in {outDir})");

            if (update)
            {
                if (expectedPath == null) { Console.Error.WriteLine("--update: no expectations file (give --expected <path>)"); return 2; }
                if (only != null) { Console.Error.WriteLine("--update with --only would drop the other programs' expectations"); return 2; }
                foreach (var k in missing) expected.Remove(k);
                foreach (var (k, v) in actual) if (k.Item2 != "custom") expected[k] = v;
                var order = OptionSets.Select((o, i) => (o.Name, i)).ToDictionary(x => x.Name, x => x.i);
                var lines = new List<string>
                {
                    "# --self-tests expectations: program, option set, sha256 of the program's outputs (tools/shaders/harness/SelfTests.cs).",
                    "# Regenerate with: spirv_harness --self-tests <out dir> --update (review the diff: each changed line is a changed translation).",
                };
                lines.AddRange(expected.OrderBy(e => e.Key.Item1, StringComparer.Ordinal).ThenBy(e => order.GetValueOrDefault(e.Key.Item2, 99))
                    .Select(e => $"{e.Key.Item1}\t{e.Key.Item2}\t{e.Value}"));
                File.WriteAllText(expectedPath, string.Join("\n", lines) + "\n");
                Console.WriteLine($"wrote {expected.Count} expectations to {expectedPath}");
                return 0;
            }
            if (expectedPath == null) Console.WriteLine("no expectations file found (selftests_expected.tsv; give --expected <path>)");
            return fail == 0 && missing.Count == 0 && (added == 0 || sets.Any(s => s.Name == "custom") || only != null) ? 0 : 1;
        }

        static TranslationFlags SetFlags(string[] a) =>
            (a.Contains("--debug-mode") ? TranslationFlags.DebugMode : TranslationFlags.None) | (a.Contains("--fmz") ? TranslationFlags.Fmz : TranslationFlags.None);

        /// --fmz-check: every program under the default option set, without and with --fmz. Passes when --fmz changes exactly the
        /// programs that have an FMZ instruction (AmpereTranslator.CarriesFmz): it must change each of them and nothing else.
        static int FmzCheck(string outDir, string only)
        {
            List<Case> cases = AllCases();
            if (only != null) cases = cases.Where(c => c.Name.Contains(only)).ToList();
            bool savedHost = StaticGpuAccessor.DesktopHost, savedF64 = StaticGpuAccessor.NoFloat64, savedBar = StaticGpuAccessor.NoDivergentBarriers, savedAbs = AmpereTranslator.NativeIAbs;
            var off = new string[cases.Count];
            var on = new string[cases.Count];
            var carries = new bool[cases.Count];
            try
            {
                Apply(new string[0]);
                foreach (var (name, flags, hashes) in new[] { ("fmz-off", TranslationFlags.None, off), ("fmz-on", TranslationFlags.Fmz, on) })
                {
                    string dir = Path.Combine(outDir, name);
                    Directory.CreateDirectory(dir);
                    Parallel.For(0, cases.Count, new ParallelOptions { MaxDegreeOfParallelism = Environment.ProcessorCount }, k =>
                    {
                        hashes[k] = RunCase(cases[k], flags, dir, out bool fmz);
                        if (fmz) carries[k] = true;
                    });
                }
            }
            finally
            {
                StaticGpuAccessor.DesktopHost = savedHost; StaticGpuAccessor.NoFloat64 = savedF64; StaticGpuAccessor.NoDivergentBarriers = savedBar; AmpereTranslator.NativeIAbs = savedAbs;
            }
            int changed = 0, bad = 0;
            for (int k = 0; k < cases.Count; k++)
            {
                bool differs = off[k] != on[k];
                if (differs) changed++;
                if (differs == carries[k]) continue;
                bad++;
                Console.WriteLine(differs ? $"FAIL {cases[k].Name}: changed by --fmz without an FMZ instruction" : $"FAIL {cases[k].Name}: has an FMZ instruction but --fmz did not change it");
            }
            Console.WriteLine($"fmz-check: {carries.Count(x => x)} of {cases.Count} programs have an FMZ instruction, {changed} changed by --fmz, {bad} wrong (outputs in {outDir})");
            return bad == 0 ? 0 : 1;
        }

        static bool Same(string[] a, string[] b) => a.Length == b.Length && a.OrderBy(x => x).SequenceEqual(b.OrderBy(x => x));

        static string OptValue(string[] args, string name)
        {
            int i = Array.IndexOf(args, name);
            return i >= 0 && i + 1 < args.Length ? args[i + 1] : null;
        }

        /// selftests_expected.tsv next to this source: searched up from the program's folder and the working folder.
        static string FindExpected()
        {
            foreach (string start in new[] { AppContext.BaseDirectory, Directory.GetCurrentDirectory() })
            {
                for (DirectoryInfo d = new(start); d != null; d = d.Parent)
                {
                    foreach (string rel in new[] { "harness/selftests_expected.tsv", "tools/shaders/harness/selftests_expected.tsv" })
                    {
                        string p = Path.Combine(d.FullName, rel);
                        if (File.Exists(p)) return p;
                    }
                }
            }
            return null;
        }

        /// Runs one program; writes its shaders (<name>[.part].spv) and the rest as text (<name>.txt); returns the sha256 of all of
        /// it. fmz: the program has an FMZ instruction (AmpereTranslator.CarriesFmz).
        static string RunCase(Case c, TranslationFlags setFlags, string dir, out bool fmz)
        {
            var env = new Env { Flags = setFlags };
            string error = null;
            try
            {
                c.Run(env);
            }
            catch (Exception e)
            {
                error = $"{e.GetType().FullName}: {e.Message}";
            }
            using var blob = new MemoryStream();
            var text = new StringBuilder();
            foreach (var (part, sp) in env.Outputs)
            {
                string file = c.Name + (part == "" ? "" : "." + part);
                byte[] bytes = sp.BinaryCode;
                File.WriteAllBytes(Path.Combine(dir, file + ".spv"), bytes);
                byte[] head = Encoding.UTF8.GetBytes($"part '{part}' spirv {bytes.Length}\n");
                blob.Write(head);
                blob.Write(bytes);
                text.Append($"[{(part == "" ? "main" : part)}]\n").Append(Describe(sp.Info)).Append('\n');
            }
            foreach (var g in env.Gpus)
            {
                lock (g.Messages) foreach (string m in g.Messages) text.Append("message ").Append(m).Append('\n');
                text.Append("queries ").Append(string.Join(",", g.DrawTimeQueries)).Append('\n');
            }
            foreach (var p in env.Programs)
                if (p.Unsupported.Count > 0) text.Append("unsupported ").Append(string.Join("; ", p.Unsupported)).Append('\n');
            if (env.Text != null) text.Append(env.Text);
            if (error != null) text.Append("error ").Append(error).Append('\n');
            lock (env.Programs) fmz = env.Programs.Any(p => p.FmzInstructions > 0);
            byte[] t = Encoding.UTF8.GetBytes(text.ToString());
            File.WriteAllBytes(Path.Combine(dir, c.Name + ".txt"), t);
            blob.Write(t);
            return Convert.ToHexString(SHA256.HashData(blob.ToArray())).ToLowerInvariant();
        }

        static string Describe(ShaderProgramInfo i)
        {
            var s = new List<string>();
            foreach (var b in i.CBuffers) s.Add($"cb {b.Set} {b.Binding} {b.Slot} {b.SbCbSlot} {b.SbCbOffset} {b.Flags}");
            foreach (var b in i.SBuffers) s.Add($"sb {b.Set} {b.Binding} {b.Slot} {b.SbCbSlot} {b.SbCbOffset} {b.Flags}");
            foreach (var t in i.Textures) s.Add($"tex {t.Set} {t.Binding} {t.Type} {t.Format} {t.CbufSlot} {t.HandleIndex} {t.ArrayLength} {t.Separate} {t.Flags}");
            foreach (var t in i.Images) s.Add($"img {t.Set} {t.Binding} {t.Type} {t.Format} {t.CbufSlot} {t.HandleIndex} {t.ArrayLength} {t.Separate} {t.Flags}");
            s.Add($"stage {i.Stage} gvpp {i.GeometryVerticesPerPrimitive} gmov {i.GeometryMaxOutputVertices} tpip {i.ThreadsPerInputPrimitive} fc {i.UsesFragCoord} " +
                  $"ii {i.UsesInstanceId} dp {i.UsesDrawParameters} rl {i.UsesRtLayer} cd {i.ClipDistancesWritten} fom {i.FragmentOutputMap}");
            return string.Join("\n", s);
        }
    }
}
