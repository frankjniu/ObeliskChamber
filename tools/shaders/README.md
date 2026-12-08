# tools/shaders: Maxwell to SPIR-V translation harness

Offline harness that turns Maxwell (SM 5.3) shader machine code into SPIR-V with two independent translators, validates
every output with `spirv-val`, and compares them. Written to run on the game's shader blobs once the dump exists; until
then it is tested on a stand-in corpus of real Maxwell binaries.

| Translator | Source | Output | Role |
|---|---|---|---|
| Ryujinx `Ryujinx.Graphics.Shader` (C#) | harness ported from SuperMarioWonderRecomp, built against the vendored copy in `translator/` | SPIR-V directly | primary candidate; also writes `results.tsv`, the binding contract |
| smo-recomp `mx_translate.c` | copied from smo-recomp | GLSL, compiled to SPIR-V by the Vulkan SDK's `glslang` | second candidate, same inputs |

## Layout

| Path | What |
|---|---|
| `harness/` | C# console `spirv_harness` (single stage or `--batch`), `StaticGpuAccessor.cs` (answers the translator's GPU queries), the synthetic Ampere checks `--warp-tests` and `--self-tests` (`SelfTest*.cs`, expectations in `selftests_expected.tsv`) |
| `translator/` | Ryujinx's shader translator, vendored from Ryubing with our changes in place (`translator/README.md`) |
| `backend/` | our SPIR-V back end (structured IR to SPIR-V; replaced Ryujinx's `CodeGen/Spirv`), compiled into the translator |
| `structure/` | our structurizer (IR basic blocks to the if/loop AST; replaced Ryujinx's StructuredProgram and goto elimination), compiled into the translator |
| `translate/` | our translator driver and bookkeeping (decode, emit, passes, back end; definitions, resources, emitter context; replaced Ryujinx's `Translation` folder), compiled into the translator |
| `spirv/` | our SPIR-V module writer (`Nx.Shaders.Spirv`; replaced Ryujinx's `Spv.Generator`) |
| `smo/` | `mx_translate.c/.h`, `mx_ops.h` (unmodified), `mx_batch.c` (parallel batch driver), `build.ps1` |
| `scripts/` | `dksh_to_corpus.py`, `corpus_to_mxs.py`, `build_corpus.py`, `check_translator.sh` (translator check, below) |
| `oracle/` | `run_oracle.py` and `expected_sascha.json` |
| `corpus/sascha_dksh/` | 289 stand-in Maxwell binaries (`.dksh`) plus the build report |
| `licenses/` | licence texts of the borrowed code |
| `build/` | git-ignored: build output |

## Build

```powershell
dotnet build tools\shaders\harness\SpirvHarness.csproj -c Release   # first restore ~2 min (an unreachable NuGet feed times out), then seconds
pwsh -File tools\shaders\smo\build.ps1                              # clang-cl + vcvars64, builds build\smo\mx_batch.exe
```

Needs .NET SDK 10, the Vulkan SDK (`spirv-val`, `glslang`; the oracle defaults to `C:\VulkanSDK\1.4.363.0\Bin`) and the
project venv (`tools\.venv`) for the scripts.

## Use

Input is a folder of extracted blocks in Wonder's layout: `manifest.tsv` (columns `id stage code_off code_size ctrl_off
ctrl_size program_start program_bytes const_off const_size code_sha1_16 code_file ctrl_file`), `code_<hash>.bin` (the code
block, SPH at `program_start`) and `ctrl_<hash>.bin` (the NVN control section; the harness reads +0x6f8/+0x6fc/+0x700
program length and constant data, +0x708 start, +0x714 stage, +0x748 work group, +0x754 shared memory).

```powershell
dotnet tools\shaders\build\bin\Release\net10.0\spirv_harness.dll --batch <corpus> --out <out> --jobs 8 [--host desktop|moltenvk] [--target-env vulkan1.3] [--no-retry]
dotnet tools\shaders\build\bin\Release\net10.0\spirv_harness.dll <code.bin> <ctrl.bin> -o x.spv
```

For GLSL text to read (the harness's own GLSL back end is gone): `spirv-cross --vulkan-semantics x.spv`.

Output: `<hash>.spv`, `results.tsv` (hash, group, stage, status, spirv-val result, bound resources in Maxwell and Vulkan
terms, translator messages, draw-time queries) and `summary.txt`. The binding scheme is Ryujinx's Vulkan one (set 0
uniform buffers with binding 0 reserved for the support buffer, set 1 storage buffers, set 2 textures, set 3 images; see
`refs\SuperMarioWonderRecomp\docs\nvn\TRANSLATOR.md`, which also explains the `ok-retry` status).

### Translator check

```bash
tools/shaders/scripts/check_translator.sh [out dir] [--no-build]   # build, --warp-tests, --self-tests; exit 0 = pass (about 10 s)
```

`--self-tests <out dir> [--update] [--expected <tsv>] [--only <name part>] [flags]` translates about 2,700 synthetic Ampere programs
(warp ops, driver scenarios, every stage's attributes and system registers, memory and atomics, textures, LOP3/PLOP3, half ops,
control flow including BRX, fixed-seed random branchy programs, the emitter helpers through reflection) under 7 option sets (none,
`--no-float64`, `--host moltenvk`, `--no-divergent-barriers`, `--debug-mode`, `--native-iabs`, all combined) and compares the sha256
of each program's outputs (SPIR-V, plus messages, queries and any error text) with `harness/selftests_expected.tsv`. It
prints pass and fail counts and exits 1 on any difference; flags limit the run to one option set. `--update` rewrites the file: a
changed line is a changed translation, so review the diff before committing it. The programs are written in the harness; nothing
comes from a game. They reach every translator line the `corpus/sascha_dksh` stand-in corpus reaches through Ampere code; what
only the Maxwell path reaches is the Maxwell decoder and emitter driver in `translate/Translator.cs` and `XmadOptimizer` (its
patterns never form from Ampere code, where every result goes through a copy).

Stand-in corpus to translator input: `scripts\dksh_to_corpus.py <dksh dir> --out <dir>` (DKSH to the layout above);
`scripts\corpus_to_mxs.py <corpus> --out <mxs dir>` (layout above to smo's stage files). The oracle does both itself.

### Differences from Wonder's harness

- Host profile `--host desktop` (default): full precision, geometry shaders, float64. `--host moltenvk` reproduces Wonder's answers.
- Stage comes from the SPH (vertex, tessellation, geometry, pixel); compute also from control +0x714 = 5, so DKSH-derived blocks work.
- `spirv-val` target defaults to `vulkan1.3`; the executable is found through `VULKAN_SDK` or `PATH`.
- Extra post-pass: `OpCapability MultiViewport` when a module decorates `ViewportIndex` without a capability (`docs/debug/001.md`).
- Integer abs (IABS and `|x|` operands) is emitted as `x * ((x >> 31) | 1)`, not `SAbs`: NVIDIA's shader compiler can hang the GPU on an integer abs of a small select (#121; technique from Mario Kart World Recomp's 0f7038e). `--native-iabs` emits `SAbs` again, for comparison.
- The translator is vendored in `translator\` with our changes made in place (Wonder builds a Ryujinx checkout with patches).

## Stand-in corpus

Real Maxwell binaries, made from freely licensed sources: Sascha Willems' Vulkan GLSL samples (MIT, commit `1cbc8d87`) rewritten by
`scripts\build_corpus.py` into the GLSL dialect of devkitPro's `uam` (set numbers removed, push constants to a uniform
block, `gl_VertexIndex` to `gl_VertexID`, and so on) and compiled by `uam` 1.0.0 (built from the official release
tarball in WSL) to `.dksh` modules. 289 of 300 shaders compile (138 vertex, 138 fragment, 10 compute, 3 geometry); the
222 distinct code blocks are what the oracle counts. Caveat: deko3d's driver constant buffer layout differs from NVN's
(`uam` README: "Internal deko3d constbuf layout"), so texture handles sit at different words than in an NVN shader. That
is why smo's translator, which hard-codes NVN's `c[2]` handle table, fails 72 of 222 blocks on this corpus
("texture handle"); Ryujinx resolves them. The corpus shows that the plumbing and instruction coverage work; the pass-rate
comparison that decides the translator must be redone on the real game shaders.

## Oracle

```powershell
$env:VULKAN_SDK='C:\VulkanSDK\1.4.363.0'
tools\.venv\Scripts\python.exe tools\shaders\oracle\run_oracle.py --dksh tools\shaders\corpus\sascha_dksh --out work\corpus\shaders_oracle_dksh --expect tools\shaders\oracle\expected_sascha.json
```

Runs both translators, re-validates every `.spv` itself with `spirv-val --target-env vulkan1.3`, prints per-stage counts
and an agreement table, and exits 0 only when the totals equal the locked baseline and the independent validation
count equals what each translator claimed. Current result: 222 blocks; Ryujinx 222 valid (206 first try, 16 after the
DebugMode retry); smo 135 valid (87 not translated, 72 of them texture handles, see the corpus caveat). About 8 s.

## Provenance and licences

| Files | From | Licence |
|---|---|---|
| `harness/*`, the else-if and FMZ changes in `translator/Ryujinx.Graphics.Shader` (formerly `spirv-else-if.patch`, `spirv-fmz.patch`) | SuperMarioWonderRecomp `tools/maxwell/` | MIT, Copyright (c) 2026 BelmanteGu (`licenses/LICENSE.SuperMarioWonderRecomp.MIT`); modified as listed above |
| `translator/` (vendored; our changes listed in `translator/README.md`) | Ryubing, commit `a82350bb77` | MIT (`translator/LICENSE.txt`, `licenses/LICENSE.Ryubing.MIT`) |
| `smo/mx_translate.c`, `mx_translate.h`, `mx_ops.h` | smo-recomp `runtime/gfx/` | GPL-3.0 (`licenses/LICENSE.smo-recomp.GPL-3.0`), unmodified |
| `smo/mx_batch.c`, `scripts/corpus_to_mxs.py` | derived from smo-recomp `tests/mx_all.c`, `tests/check_all_shaders.py` | GPL-3.0 |
| `corpus/sascha_dksh/*.dksh` | compiled from SaschaWillems/Vulkan GLSL by `uam` 1.0.0 | sources MIT (Sascha Willems); `uam` is zlib-style plus Mesa MIT; output carries the source licence |
| `ampere/decoder/*.cs` (decode rules) | inverted from Mesa NAK `src/nouveau/compiler/nak/sm70_encode.rs` (no code copied); gaps filled by nvdisasm bit probing (`ampere/probe`) | MIT, Copyright © 2022 Collabora, Ltd. (`licenses/LICENSE.mesa-nak.MIT`) |

## Changes for the NVN back end (S4d)

- PIXLD (formerly the five `spirv-pixld-*.patch` files, now in `translator/`): PIXLD.MY_INDEX reads `gl_SampleID` (new `IoVariable.SampleId`), `gl_PerVertex` declares `ClipDistance[7]`. Before the patch 33,361 of 33,744 pixel blocks hit "Shader instruction Pixld is not implemented"; after it none do.
- `StaticGpuAccessor.cs`: the host profile reports no fragment shader interlock, so no module needs `SPV_EXT_fragment_shader_interlock`.
- `scripts/make_code_corpus.py <corpus> --out <dir> [--verify <results dir>]`: collapses the 67,506-block survey corpus to the 13,016 distinct code blocks, keyed by the first 16 hex digits of sha1(code). `--verify` checks that blocks sharing code gave identical SPIR-V (9,750 groups, 0 differ).

`spirv-nan.patch` was carried from Wonder but never applied (Wonder's published numbers were built without it); it was left out of the vendored translator and stays in git history.

## Cache completeness (S40)

- `scripts/gap_corpus.py <romfs> --cache <spirv dir> --out <dir> [--programs programs.bin] [--all]`: scans the game files the way the
  setup tool does (MaterialArchive.arc and every pak MTRL asset, read from the paks, not from retrotool output) and writes the blocks
  the cache lacks as a `--batch` corpus plus `gap_report.json`. The survey corpus had missed 85 gun fragment blocks (328 programs)
  because retrotool stopped part way through `SamusGunMP1.pak`; see `docs/S40.md`.

## Fortune's Weave (nn::gfx, NVN2)

- `ampere/extract_corpus.py` also reads BNSH containers (`--romfs`, zstd), BNSH in `--main`, and DLSS CUDA kernels (`--exefs`);
  `docs/AMPERE.md` section 8. Results, commands and what the runtime needs: `notes/shaders.md` at the repo root.
- Translator changes (formerly patches, now in `translator/`): `ampere-resource-slots.patch` (32 constant banks and storage slots), `ampere-bindless-pool.patch` and
  `ampere-no-bindless-to-array.patch` (handles that are not one constant-buffer word index the texture and sampler pools),
  `ampere-bindless-offsets.patch` (offset emulation for pool-indexed textures).
- Harness: `--texture-pool N` / `--sampler-pool N` (pool array lengths, default 65536 / 4096), `--trace` (single block: stack of
  an exception), CUDA kernels through `CudaKernel.cs` (work group as specialization constants 0..2).

## Native fp16 and register questions (measurement tools)

Two questions decide whether native fp16 or other shader edits are worth building: how much of the hot shaders is half-precision math,
and how many registers our translation costs against the console's compiler. Nothing here holds or writes game data; the tools read the
player's own corpus and shader cache where they are and print counts.

- `sassdecode --census <corpus> --hashes 6385c299,ee541a5d,... [--out census.tsv]`: per console block, instruction classes (packed-half
  ALU, half packs and conversions, `.F16` texture results, fp32 ALU), the console's register count (control +0x4c, inferred) and the most
  frequent mnemonics. Corpus from `ampere/extract_corpus.py` (docs/AMPERE.md section 8).
- `fp16_census.py --hashes ... --spirv <cache>/spirv [--edited <cache>/edited] [--sass census.tsv]`: joins that with the translated
  SPIR-V (instructions, `UnpackHalf2x16` / `PackHalf2x16` calls the front end added) and marks shaders whose half share is 10% or more as
  candidates for a timing variant. `--self-test` checks the SPIR-V reader.
- `[nvn] pipeline_stats = <hash prefixes>|all` (runtime/docs/CONFIG_DEV.md) logs the driver's statistics of each pipeline with a listed
  shader (registers, instructions, as the driver names them) beside the console's register count; `pipeline_stats_report.py <log>` makes
  the table, `--compare A.log B.log` the differences between two runs (translated vs edited, a pass off vs on). `--self-test` checks the parser.

Which shaders a player's sessions have drawn with: `shader_usage.py --keys pipeline_keys.bin --results <cache>/results.tsv` joins the
prewarm key file (every graphics pipeline a draw created, with its shader hashes) and `<keys>.seen` (last session per key) with Set up's
`results.tsv`, and counts per stage how many translated shaders were drawn ever, in the last N sessions, and never. Compute and tessellated
shaders are not in the key file. `--used-out` lists the drawn hashes, most recent first. Reads files only.

Instruction forms only never-drawn shaders use: `sassdecode --forms <corpus> --out forms.tsv`, then `instruction_forms.py --forms forms.tsv
--used used.txt [--rare 3]` (used.txt from `shader_usage.py --used-out`). The translator works instruction by instruction, so checking the drawn
shaders covers their forms; a form only never-drawn shaders hold is the short list to check on purpose. Compute is left out unless
`--include-compute` (the key file does not record it).

## Shader verifier (`nxrt_shader_verify`, runtime/apps/shader_verify.cpp)

Runs two translations of the same shader on the GPU with identical seeded inputs and compares every output word (any NaN equals any NaN).
`--a` is the reference folder (the shader cache's `spirv`), `--b` the candidate (a new translator's output, a SPIR-V pass, `edited`); without
`--b` it runs A twice and reports shaders whose output is not deterministic. Bindings are matched by their NVN meaning from each folder's
`results.tsv`, so the two translations may number their bindings differently. Fragment shaders (second stage, not yet run on a GPU) are drawn as one
triangle over 32x32 float/int targets by our own vertex shader (runtime/apps/verify_stub_vs.h), which feeds every input seeded per-vertex values; the
targets compare like storage images. First stage: compute shaders with uniform and storage buffers
and 2D/3D/cube/array colour textures and storage images; other shapes are reported `unsupported`. Buffers compare bit for bit; float images
treat any NaN as equal to any NaN. Output, one line per shader:

| Status | Meaning |
|---|---|
| `pass` | every output word equal for every seed, and the shader wrote something (the detail counts the words; "native subgroup size" means the GPU could not run it 32 lanes wide) |
| `fail` | the first differing word, with the seed and how many words differ |
| `untested` | no output word changed in any seed: the inputs never reached a store, so nothing was proven |
| `nondeterministic` | two runs of the same module differ (atomics, races): not comparable |
| `unsupported` | a shape this stage does not handle, or input bindings that do not match between A and B |
| `missing`, `error`, `not-run` | B lacks the module; a load or Vulkan failure; not run after a device loss |

A pass proves equality on the inputs tried, not on every input: branches that need particular constant values (light types, cascade counts)
are reached only with inputs captured from real draws (planned).

Real inputs: `[nvn] verify_capture = <hash prefixes>` (runtime/docs/CONFIG_DEV.md) makes a game session write the buffers and work-group
counts of the first few dispatches of those compute shaders to `verify_capture/<hash>/<n>/`; `--capture verify_capture` then runs each
captured dispatch (with every seed, which fills only what was not captured: textures, images). Without `--hashes`/`--all` it runs the
captured shaders. Random inputs rarely pass real guards (a particle count and each particle's age, a rectangle from c[0]): on the Dec 6
desktop run 87 of 150 compute shaders came out `untested`. A capture holds the game's data (constants, buffers), so it stays on the
tester's disk like `shader_replace_dir`'s files: never committed, never shipped. Pixel and vertex shaders would follow the same way.

    nxrt_shader_verify --a <cache>\spirv --b <candidate>\spirv --hashes ee541a5d,8ab94383 [--seeds 8] [--out verify.tsv]

Loop budget (`--loop-cap N`, default 262144, `0` turns it off): a seeded constant-buffer word that a loop reads as its count (a light
count, a skinning weight count) can make the loop run hundreds of millions of times, and the driver then resets the GPU (Dec 7 desktop
run: 3 of 3,688 shaders). The verifier gives every invocation one budget of loop-header passes, shared by all its loops
(`runtime/apps/verify_loopcap.h`), the same on both sides. A result's detail says how many loops were capped and how many could not
be (those can still hang). When A and B have different loop shapes the shader is reported `unsupported`, because their loops would stop
at different points. A pass under a cap that was reached covers only the capped run of the loop. The tool does not report whether the
budget ran out.

Shaders the port never runs (`--not-used list.txt`, one hash prefix per line, `#` starts a comment): reported `not-used` and not run.
The console's NVIDIA DLSS module (subsdk0) carries 121 CUDA kernels that the translator turns into compute shaders. Our runtime
replaces that module, so none of them run in the port. Make the list on the tester's PC from the corpus (`cuda_kernels.tsv`) and keep
it there with the corpus. Shaders whose results legitimately change from run to run (`--may-vary h1,h2`), such as a float sum built
by atomics in completion order (ef6da91d) or a suspected race (77e4809e), are reported `varies` instead of `nondeterministic`.

### After a translator update

- **Lighting edit** (`lighting_edit.py`): the edit is reviewed against the TESTED SHA-256 of the translated module. When a translator
  change gives that shader a new SHA-256, the exact edits (`probes`, `fake_loops`) are redone on the new module and written only if
  `nxrt_shader_verify` (8 seeds with `--finite`: no inf/NaN or huge inputs, since the probes edit skips weight-0 probes where the plain shader computes 0 x inf; plain new module as A, edited as B) passes; `sun_shadows` (not exact) needs a new review, so only the exact edits are written then (fake_loops changes the loops, which the verifier cannot compare). Otherwise the
  shader stays plain and `edit.json` names why under `left_alone`. The release package carries the checker in `tools/shaders/bin` when
  `make-release.ps1` finds `nxrt_shader_verify.exe` in the runtime DLL's build folder.
- **Every shader** (`translator_regress.py`): `--old` (the cache's `spirv` folder from the old translator) against `--new` (the same
  shaders from the new one). Byte-identical modules are skipped; changed ones go to the checker in batches, a lost GPU skips that shader
  and goes on. `--used` (from `shader_usage.py --used-out`) runs drawn shaders first; `--baseline` (an A-against-itself report of the
  old folder) separates regressions from shaders that never passed. Exit 1 on any regression. Local only: both folders are the
  player's own game.

`--stats` (needs VK_KHR_pipeline_executable_properties; NVIDIA offers it): each report line also gets the driver's register count and
binary size for A and B (`; A regs 167, binary N; B regs 128, binary M`), from the same pipelines the check makes. A register-count
experiment on an edited shader then needs no game run: `nxrt_shader_verify --a <plain> --b <edited> --hashes <h> --stats --finite`.
