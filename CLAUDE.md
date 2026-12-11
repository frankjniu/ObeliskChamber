# CLAUDE.md: briefing for Claude Code sessions on ObeliskChamber

Read this before proposing or changing anything: the project, the rules, how to measure and where things are. For any performance idea or work, also read `docs/PERF_STATE.md`: where the time goes, what was tried (check every speed idea against it), what is in flight and what to explore first.

**ObeliskChamber** is a PC port, by static recompilation, of Fire Emblem: Fortune's Weave. ARM64 game code is lifted to C++ (`recomp/`), linked against a Windows runtime (`runtime/`) that emulates the console's OS services and translates NVN graphics to Vulkan. Players build the game code locally from their own copy of the game.

## 1. Rules (non-negotiable)
- **Nothing from the game in the repo:** no game files, dumped shaders, decompiled game code, assets or text. Native code we write ourselves is fine. Game addresses already in `recomp/games/fefw` (hot.txt, inline.txt) are the existing exception; don't add game data beyond that kind.
- **Credit** any technique taken from another project in the commit, the PR and the code comment. Read others' code only where its license allows; from closed-source projects take ideas only, never code, and never decompile their binaries.
- **Switch + A/B:** off by default and measured. **Merge rule** (Kai, Dec 2026): a change merges when it
  1. is exact (screenshots match within run-to-run noise, or the PR names an intended visual change offered as a player option) and never worse beyond noise in any batch on any tested machine (mean fps, 1% low, GPU ms, hitches, load times), and
  2. either gains clearly on at least one machine (ranges apart), or leans the same way in every batch (on two machines where possible) and has a measured benefit besides fps: fewer copies, barriers or dispatches, less video memory, fewer registers, or a larger gain on weaker hardware.
  Changes that add real complexity or risk without removing work still need a clear gain. Say in the PR which case applies. Remove the switches of ideas that meet neither.
- **No `-march=native` in release builds.** Consider AMD and Intel GPUs: say what a change does on each, or keep it vendor-gated.
- **Git:** never force-push or delete remote branches; never amend pushed commits. No @-mentions in GitHub text. Don't post on issues (draft the text for the owner); PR comments are fine. The owner merges the PRs made for this repo, so every PR must be safe to merge as it stands.
- **Each PR that changes code, build files or tests gets a reviewer pass** (a separate read-only agent: `pr-reviewer`, two or three independent ones for hardware we can't test), and its findings are verified before reporting. Docs-only PRs skip it (Kai, Dec 11 2026).
- **Reports:** say when a log wasn't read in full, and give numbers with the runs and ranges behind them.

## 2. Machines and where the time goes
| Machine | Hardware | Role |
|---|---|---|
| Desktop | i7-13700K, RTX 3090 Ti, 4K display | Main target; 4K GPU work |
| Laptop | i7-10870H, RTX 3070 Laptop, 16 GB | Unattended A/B suites, 2560x1440 output |

Measured state (where the time goes) is in `docs/PERF_STATE.md` section 2.

## 3. Tried
`docs/PERF_STATE.md` section 3. Propose a tried idea again only with a reason the earlier measurement doesn't cover.

## 4. In flight (leave these to their owners)
`docs/PERF_STATE.md` section 4: open PRs and planned items. Pick something else unless asked.

## 5. Explore first
`docs/PERF_STATE.md` section 5: barely touched directions, each with what to measure first. Start there when looking for new work.

## 6. How to measure
- **Test suites and A/B runner:** `tools/test/run_suite.ps1` (`run <suite>`, `ab`, `queue`). Read `docs/TESTING.md` before running or changing tests: suites and cases, sandboxing (own ini and save copies, never the real ones), the run record, the A/B verdict, and "Measuring by hand" (`ab_run.ps1`, `perf_report.py`, GPU-bound runs, which log lines matter and what the optional log categories cost). Routes and scene meanings: `docs/PERF_ROUTES.md`.
- **Test builds get PGO** (runtime and lifted game code) **and ThinLTO** (lifted game code only), never `-march=native` or an instrumented build, both sides from the same profiles: `docs/TESTING.md` ("Build every test build with PGO and ThinLTO").
- **Long logs go through `log-digest` first:** a game log, run record, perf_report or testrun output longer than a few hundred lines is never read raw (no `cat`, no Read of the whole file); hand it to the `log-digest` agent and read its tables. A `grep`/`Select-String` for named lines, or a short window around a line it points to, is fine. Numbers from it that go into a report are checked against the raw lines (or by `claims-check`).
- **Settings:** every key has a row in a topic file under `runtime/docs/config/` (player and tuning keys, with a Kind column; `runtime/docs/CONFIG.md` is the short index and the rules) or in `runtime/docs/CONFIG_DEV.md` (logging, profiling, measurement, test). Find a key with grep (`runtime/docs/CONFIG.md` shows how) and read only the topic file it is in, not every file. The build warns about a key the code reads with no row. A new key needs a row in the right topic file; a key players may change also goes in `docs/SETTINGS_GUIDE.md`.
- **Noise:** the laptop's run-to-run spread is about ±2% on mean fps and more on 1% lows. Use 4–5 runs a side, and treat overlapping ranges as no clear gain. A merge on consistent direction (merge rule, section 1) needs at least two batches or two machines, each batch's direction reported; one batch is not enough.

## 7. Where things are
| Area | Files |
|---|---|
| Lifter (ARM64 → C++) | `recomp/nxrecomp/` (`lift/a64.py`, `lift/tier2`, `opt.py`, `funcs.py`, `jumptables.py`); helper headers `recomp/include/nxrecomp/` (`ctx.h`, `cxx*.h`, `neon.h`, `fpexact.h`); per-game `recomp/games/fefw/` (hot.txt, inline.txt, config.py) |
| Game build | `game-build/fefw/src/` (`fefw_main.cpp`, `fefw_hle.cpp`), `game-build/release/fefw_build.py`; `docs/BUILDING.md`, `docs/PGO.md` |
| Calls, HLE, SDK overrides | `runtime/src/core/dispatch.cpp` (flat function table, thunks), `abi_glue.cpp`; overrides via `hle_register` + `module_override_symbol` (example: `kernel/busy_mutex.cpp`) |
| Threads and scheduling | `runtime/src/kernel/sched.cpp`, `kernel/` |
| Memory | `runtime/src/mem/memory.cpp` (heap section, lazy commit), `mem/write_watch.cpp` (write tracking for pool copies) |
| NVN → Vulkan | `runtime/src/gfx/nvn/`: `nvn_replay.cpp` (draw path, 6.8k lines), `nvn_cmdq.cpp` (record worker), `nvn_gpu.cpp` (barriers, passes), `nvn_gpu_pool.cpp` (imports, mirrors), `nvn_gpu_texture.cpp` (textures, census), `nvn_pipeline.cpp`, `nvn_shaders.cpp`, `api_dlss_replay.cpp` |
| Shaders | Offline translation at Set up: `tools/shaders/` (our C# translator, derived from Ryujinx's; check with `scripts/check_translator.sh` plus the desktop game-corpus byte comparison); per-shader edits `tools/shaders/lighting_edit.py`. Loading and SPIR-V patching at run time: `runtime/src/gfx/nvn/nvn_shaders.cpp`, `nvn_spirv_patch.cpp` |
| Files | `runtime/src/services/fs_romfs.cpp` |
| Perf tools | `tools/perf/` (`ab_run.ps1`, `perf_report.py`, `hitch_detail.py`, `shot_diff.py`, `prof_hitch.py`) |
| Code map | `docs/CODEMAP.md`: every source file of ours with its size and the first sentence of its header comment. Start there before searching; regenerate with `python tools/dev/codemap.py` after adding, moving or re-describing files (CI fails when it is stale: `python tools/dev/codemap.py --check`) |
| Claude Code setup | `.claude/agents/` (section 8), `.claude/settings.json` hooks (`.claude/hooks/guard.py`, `session_start.py`) |

## 8. Working with Claude Code
- **Agents** (`.claude/agents/`, each file says when to use it; not general-purpose agents): `pr-reviewer` for the reviewer pass (section 1), `log-digest` for long logs (section 6), `code-explorer` to locate our code, `claims-check` as a separate accuracy pass on an A/B report or research write-up before it goes to Kai (the pass that wrote a text doesn't approve it; short status reports skip it), and `researcher` / `gpu-researcher` / `cpu-researcher` / `codegen-researcher` / `recomp-scout` for research rounds, given the area thread's notes. A research round runs at most three or four focused agents at once.
- **Guard hook:** `.claude/hooks/guard.py` blocks force-push, pushes to master, remote branch deletes, amending pushed commits, `git add --force`, commits with staged game data, and `-march=native` added to release build files. If it blocks something legitimate, ask Kai; don't work around it.
- **Change only what was asked.** No opportunistic improvements, renames or reformatting outside the change.
- **Keep output small:** filter builds, logs and diffs (`tail`, `grep`, `Select-String`), and turn on only the log categories a question needs for a run.
- **Don't build on:** `tools/perf/routes/fefw_map.tt` for walking tests (it has no walking; use Kai's `my_route.tt` or `tools/test/routes/perf_walk.tt`); switches of ideas that weren't merged (git history only); `tools/perf/ab_run.ps1` for new work once `run_suite.ps1 ab` has been checked against it on a PC.
- **Long sessions:** before starting fresh, write a short note: what changed, what is still broken, the next test to run.

# Compact instructions
When compacting, keep the task, the branch and PR numbers, A/B numbers with their runs and ranges, files changed, and open questions. Drop file listings and log output.
