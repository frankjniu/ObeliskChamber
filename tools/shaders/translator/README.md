# tools/shaders/translator: Ryujinx's shader translator, vendored

The Ampere-to-SPIR-V translator the harness (`../harness`) builds on, copied into this repository so Set up and the release
build no longer clone Ryujinx and patch it at build time. This is the first step to replacing it piece by piece.

**Replaced so far:**
- Ryujinx's `Spv.Generator` (the SPIR-V module writer) is gone; our own writer is `../spirv` (`Nx.Shaders.Spirv`). The Khronos SPIR-V
  header it carried is `../spirv/Khronos/spirv.cs`.
- Ryujinx's SPIR-V back end (`CodeGen/Spirv`: structured IR to SPIR-V) is gone; our own back end is `../backend` (`Nx.Shaders.Backend`),
  compiled into this assembly because it reads the translator's IR types. `../translate/TranslatorContext.cs` calls it.
- Ryujinx's structurizer (`StructuredIr`: StructuredProgram, StructuredProgramContext, PhiFunctions, GotoElimination, GotoStatement, AstOptimizer;
  IR basic blocks to the if/loop AST) is gone; ours is `../structure` (`Nx.Shaders.Structure`), also compiled in. The AST node types
  and the resource definitions in `StructuredIr` were Ryujinx's until moved to `../ast` and `../translate` (below).
- Ryujinx's IR optimizations (`Translation/Optimizations`: Optimizer, Utils, ConstantFolding, Simplification, BranchElimination,
  DoubleToFloat, XmadOptimizer, GlobalToStorage, BindlessElimination, BindlessToArray) are gone; ours are `../passes` (`Nx.Shaders.Passes`),
  also compiled in. GlobalToStorage and the bindless passes were also compared on a scratch set
  of 101 synthetic programs under 6 setups, since the sample corpus reaches none of their helper or bindless paths.
- Ryujinx's transforms (`Translation/Transforms`: ITransformPass, TransformPasses, DrawParametersReplace, ForcePreciseEnable,
  VectorComponentSelect, TexturePass, SharedStoreSmallIntCas, SharedAtomicSignedCas, ShufflePass, VertexToCompute,
  GeometryToCompute) are gone; ours are also in `../passes`. They were also compared on
  a scratch set of 188 synthetic programs (Ampere and hand-encoded Maxwell: texture offsets, four-offset and bindless gathers,
  non-normalized coordinates, gather bias, SNORM buffers, vector indexing, draw parameters, small shared stores and signed shared
  atomics, vertex and geometry shaders as compute; 1,701 translations) under 7 host setups, since the sample corpus reaches few of
  their paths.
- Ryujinx's CFG and SSA construction and call handling (`Translation`: ControlFlowGraph, Dominance, Ssa, RegisterUsage, FunctionMatch (deleted with the Maxwell path),
  HelperFunctionManager) are gone; ours are also in `../passes`. They were also compared on a scratch set of 426 hand-encoded
  Maxwell programs (calls with branches, loops, conditional returns and predicate writes; the FSI helper patterns and near misses;
  unreachable blocks; doubles on a host without fp64; shuffles on 32-wide subgroups; 1,278 translations under 3 setups) and again on the earlier
  scratch sets, since the sample corpus has no calls and reaches few of their other paths.
- Ryujinx's translator driver and bookkeeping (all of `Translation`: Translator, TranslatorContext, TransformContext, EmitterContext,
  EmitterContextInsts, ResourceManager, ResourceReservations, ShaderDefinitions, ShaderHeader, AttributeUsage and the small enums
  and records) are gone; ours are `../translate`, also compiled in. Their types keep the namespace `Ryujinx.Graphics.Shader.Translation`
  and their names (the harness and the Ampere front end use the public ones). They were also compared on a scratch set of 51
  driver scenarios under 10 host and graphics-state setups (stage linking, VertexA/VertexB, the generated geometry and vertex
  passthrough shaders, transform feedback native and emulated, alpha test, alpha to coverage, BGRA swap, viewport and depth
  modes, tessellation, OpenGL and GLSL, vertex and geometry as compute; 510 runs), on every emitter helper called through
  reflection (161 overloads, 210 calls), and again on the earlier scratch sets (also with an extra descriptor set for arrays),
  since the sample corpus reaches few of these paths.
- Ryujinx's GLSL back end (`CodeGen/Glsl` with its helper functions, and `Ryujinx.Common`'s `EmbeddedResources` that loaded them) is
  gone, with no replacement: `TargetLanguage.Glsl` now throws `NotSupportedException`, and the harness has no `--glsl` any more. For
  GLSL text to read, run `spirv-cross --vulkan-semantics` on the SPIR-V. The self-tests' GLSL variants went with it (5,796 of the
  24,500 expectations); every other expectation is unchanged. The setups only they ran (driver `c` and `f`: TrianglesAdjacency,
  alpha test Equal and NotEqual; texture `g` and `gd`: their format and flag combinations; memory `ogl`: the OpenGL API) came
  back as SPIR-V variants `cv`, `fv`, `gv`, `gdv` and `spvgl` (4,347 expectations, made by the build before the GLSL removal).
- The Ampere front end no longer is a partial of Ryujinx's `InstEmit`: the Maxwell emitter helpers it used (constant-buffer,
  local and shared loads and stores, atomics, votes and ballots, float and integer comparisons, predicate logic, half
  immediates) and the decoder enums it names are our copies in `../ampere/frontend/EmitHelpers.cs`, the LOP3 truth tables in
  `../ampere/frontend/AmpereLop3.cs`, and `AttributeMap` (used by the driver) in `../translate/AttributeMap.cs`. Ryujinx's
  Maxwell emitters kept their own originals until the Maxwell path went (below). ALD, AST, IPA, OUT and S2R no longer run Ryujinx's
  Maxwell emitters on a transcoded opcode (`RunMaxwell`, gone): `../ampere/frontend/EmitAttributes.cs` has our copies of
  `InstEmitAttribute` and `InstEmitMove.S2r` (with the portable warp lowering), taking the decoded Ampere fields; the self-tests
  gained `attr.*.reg_edges` (expectations from the build before).
- Ryujinx's Maxwell path is gone (the game is NVN2/Ampere only): the decoder (`Decoders`) and the instruction emitters
  (`Instructions`), the Maxwell entry point (`Translator.CreateContext` and its graphics definitions from the Maxwell shader
  header) and the FSI function matching (`FunctionMatch`, which only ever matched Maxwell called functions; an Ampere
  program is one function, so it returned at once). The small types the driver and the Ampere front end still need are
  ours: `../translate/DecodedProgram.cs` (the decoded program, its functions and blocks, the op record, the emitter
  delegate; only the Nop name the front end gives every op) and `../translate/Register.cs` (registers, with the uniform
  registers). The emitter context lost what only Maxwell emitters used (the current op and block, the BRX target chain),
  and the front end's copies of the decoder enums are plain types. The harness answers a Switch 1 block with status
  `unsupported` (Switch 1 layout). The Maxwell test material went with it (the `corpus/sascha_dksh` stand-in corpus and its
  scripts, the oracle comparing with smo-recomp's translator, `smo/`). Self-tests and warp tests unchanged; the
  `--debug-mode` instruction comments are the same text.

Each replacement writes byte-identical output to the code it replaced, checked on the game corpus on a PC (12,009 of 12,009 modules
identical in a byte comparison of the two `spirv` folders, also with `--debug-mode` for the structurizer). Until the Maxwell path
went, each was also checked in any build on the 45 synthetic programs of `--warp-tests` and the 222 code blocks of the Maxwell
stand-in corpus `corpus/sascha_dksh` under 7 option sets (now in git history). The checks after a translator change are now:
- `../scripts/check_translator.sh` in any build (build, `--warp-tests`, `--self-tests`: about 3,300 synthetic Ampere programs
  under 7 option sets against `../harness/selftests_expected.tsv`; `../README.md`, Translator check), which reaches everything
  the sascha corpus reached through Ampere code;
- the game corpus on the desktop (`--batch`, default and `--debug-mode`): every module byte-identical to the build before.

- Ryujinx's IR types (`IntermediateRepresentation`: basic blocks, operations, operands, phis, the instruction, storage, I/O
  and texture flag enums) are now `../ir`, moved with a header naming each file's origin and otherwise unchanged (namespace,
  enum values, operand encoding and collection types kept), also compiled in.

- Ryujinx's AST node types and resource definitions (`StructuredIr`) and `CodeGen/CodeGenParameters` are now ours, moved the
  same way: the AST nodes, the structured program and function and the helper function mask in `../ast`; the buffer, texture,
  memory and I/O definitions, `ShaderProperties` and the instruction and operand type tables (`InstructionInfo`, `OperandInfo`,
  entry for entry) in `../translate`; `CodeGenParameters` in `../backend`. Namespaces, collection types (so resource listing
  order) and exception texts kept.

- Ryujinx's shared types at the assembly root (the gpu accessor interface with its default answers, graphics state, program
  info and descriptors field for field, the support and vertex info buffers, the stage, topology, sampler type and texture
  format enums with their name strings) are now `../api`, moved the same way. `Ryujinx.Common` is gone: `BitUtils.DivRoundUp`
  is written out in `../translate/ResourceManager.cs`, and the graphics state's and buffers' `Array8`, `Array32` and `Array73`
  are our `[InlineArray]` structs (`../api/InlineArrays.cs`; same sizes and field offsets, and the buffers' SPIR-V layout
  comes from their `GetStructureType`, unchanged).

What is left of Ryujinx here: no C# sources, only this README, the licence and the build files (the csproj and
`Directory.Build.props`).

| Folder | Upstream | Changes |
|---|---|---|
| `Ryujinx.Graphics.Shader/` | `src/Ryujinx.Graphics.Shader` | now only our csproj (the sources moved to `../api`, `../ir`, `../ast`, `../translate` and `../backend`; the former patches below are in them); it compiles our folders and the Ampere front end in `../ampere/frontend`, and references the Ampere decoder and `../spirv`) |

**Upstream:** Ryubing (the community continuation of Ryujinx), `git.ryujinx.app/ryubing/ryujinx`, commit
`a82350bb774f70fcbd41c9987bf67a3775409963`. **Licence:** MIT, Copyright (c) Ryujinx Team and Contributors: `LICENSE.txt` here (also
`../licenses/LICENSE.Ryubing.MIT`). Files not listed above were copied unchanged (without `obj/` and `bin/`).

**Changes now go in as normal commits** to these files, credited in the commit message like any other change. There are no patch files
any more; the former ones are in git history (`tools/shaders/harness/translator/*.patch` before this folder was added). A change that
alters any translated shader still needs a new `SHADER_TRANSLATOR_VERSION` (launcher `setup.rs`) so players' caches are translated
again, and a `translator_regress.py` run (`../README.md`, "After a translator update").

## Former patches, now in the sources

| Former patch | File | Why |
|---|---|---|
| `portable-warp-shuffle` | `Translation/HelperFunctionManager.cs` (now `../passes/HelperFunctionManager.cs`) | NVIDIA SHFL clamp and five-bit operands, safe invalid source; 32-lane warps emulated in wider subgroups (AMD wave64) |
| `portable-warp-move` | `Instructions/InstEmitMove.cs` (removed with the Maxwell path; the Ampere front end's copy: `../ampere/frontend/EmitAttributes.cs`) | portable warp lowering (lane id and lane masks on the invocation's own 32-lane half; native on 32-wide subgroups) |
| `portable-warp-vote` | `Instructions/InstEmitWarp.cs` (removed with the Maxwell path; the Ampere front end's copy: `../ampere/frontend/EmitHelpers.cs`) | portable warp lowering (votes on the invocation's own 32-lane half; native on 32-wide subgroups) |
| `spirv-else-if` | `CodeGen/Spirv/SpirvGenerator.cs` (now `../backend/SpirvBackend.cs`) | "else if" chains emitted as nested selections; before, every ElseIf/Else after the first If was unreachable (from SuperMarioWonderRecomp `tools/maxwell`, MIT, BelmanteGu) |
| `spirv-pixld-iovariable` | `IntermediateRepresentation/IoVariable.cs` (now `../ir/IoVariable.cs`) | PIXLD: new `IoVariable.SampleId` |
| `spirv-pixld-iomap-spirv` | `CodeGen/Spirv/IoMap.cs` (now `../backend/Interface.cs`) | PIXLD: SPIR-V built-in SampleId |
| `spirv-pixld-iomap-glsl` | `CodeGen/Glsl/Instructions/IoMap.cs` (removed with the GLSL back end) | PIXLD: GLSL `gl_SampleID` |
| `spirv-pixld-declarations-spirv` | `CodeGen/Spirv/Declarations.cs` (now `../backend/Interface.cs`) | PIXLD: SampleRateShading capability and `ClipDistance[7]` |
| `spirv-fmz` | `Instructions/InstEmitFloatArithmetic.cs` (removed with the Maxwell path; the Ampere front end has no FMZ handling yet) | FMUL/FFMA honour the FMZ mode: 0 * Inf/NaN gives 0 as on the hardware, not NaN (from SuperMarioWonderRecomp `tools/maxwell`, MIT, BelmanteGu) |
| `spirv-pixld-instemit` | `Instructions/InstEmit.cs` (removed with the Maxwell path) | PIXLD.MY_INDEX reads the sample index, other modes write 0 (upstream left the register unwritten: undefined in SPIR-V) |
| `ampere-uniform-registers` | `Decoders/RegisterConsts.cs` (now `../translate/Register.cs`) | SSA room for the Ampere uniform registers UR0-62 and UP0-6, kept as Flag registers 4..75 |
| `spirv-call-args` | `StructuredIr/AstOptimizer.cs` (now `../structure/Cleanup.cs`) | call arguments stay locals (GenerateCall crashed on texel-fetch scale calls); atomics with an unused result are kept; atomics and calls are not propagated into their use (they ran twice) |
| `spirv-g2s-c0-base` | `Translation/Optimizations/GlobalToStorage.cs` (now `../passes/GlobalToStorage.cs`) | a global address made of two constant-buffer values prefers the c[0] (driver) addend as the storage descriptor |
| `ampere-resource-slots` | `Translation/ResourceManager.cs` (now `../translate/ResourceManager.cs`) | NVN2's 32 constant banks (push constants in c[0x18]) and up to 32 storage buffers |
| `ampere-bindless-pool` | `Translation/Optimizations/BindlessElimination.cs` (now `../passes/BindlessElimination.cs`) | bindless handles not pinned to one constant-buffer word index the texture and sampler pools, whatever produced them |
| `ampere-no-bindless-to-array` | `Translation/Optimizations/Optimizer.cs` (now `../passes/Optimizer.cs`) | no BindlessToArray on Vulkan (an NVN2 uniform block's size is not known offline); fine derivatives from NVN2's SHFL.BFLY + FSWZADD spelling become OpDPdx/OpDPdy (helper lanes take part) |
| `ampere-bindless-offsets` | `Translation/Transforms/TexturePass.cs` (now `../passes/TexturePass.cs`) | texture offset emulation for pool-indexed textures keeps the sampler binding and index (a bindless sample with a non-constant offset threw) |

`spirv-nan.patch` (Maxwell clamp/min/max drop NaN, from SuperMarioWonderRecomp) was carried in the repo but never applied by the
build, so it is not in these sources either; it stays in git history.

Check when this folder was made: the harness built from it translated a local corpus of 12,009 shaders byte-identically to the
build from the patched Ryubing checkout.
