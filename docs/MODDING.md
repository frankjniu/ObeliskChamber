# ObeliskChamber modding: how mods work, what they can do, and the limits

For mod makers, and for a modding-only Claude project. First compiled 2026-12-05 at master `b42ce15` (after PR #327); checked against release 0.4.0 (tag `v0.4.0`) on 2026-12-10. The mod loader, mod API, hook sites and Set up's patch handling did not change between those two points; what 0.4.0 changed for mods (native routines, callee-saved registers in locals, the Camera Speed setting) is noted where it applies. Paths are repo paths. Where this file and the code disagree, the code wins: the sources of truth are `runtime/include/nxrt/mod_api.h`, `runtime/include/nxrt/hooks.h`, `runtime/docs/MOD_INTERFACES.md`, `runtime/docs/CONFIG.md` (section "Mods and mod compatibility"), `runtime/src/services/mods_dll.cpp`, `game-build/release/fefw_build.py` (Set up) and `launcher/src-tauri/src/mods.rs` / `mod_install.rs`.

Scope: what mods can do on ObeliskChamber and how, the limits, and the house rules. Work on the recomp itself (runtime, lifter, GPU) stays in the main project. Mod capabilities that need runtime changes are built there, not in the modding project.

---

## 1. What ObeliskChamber is, as far as mods care

- **What it is:** a static recompilation of *Fire Emblem: Fortune's Weave* (update 131072, `main` build ID `DB93B0125F4850601D61C3EDDE012F8EB2ECFE77`) for Windows (Linux through Proton/Wine). It is a fork of Goldoire's fefw-recomp, under GPL-3.
- **How the game code gets built:** the game's ARM64 code is lifted to C++ ahead of time and compiled into `ObeliskChamber.exe` on the player's PC by **Set up** (the launcher runs `fefw_build.py`). The runtime `fefw_rt.dll` emulates the console's OS services and translates NVN graphics to Vulkan.
- **Consequences for mods:**
  - There is no JIT. A code patch that an emulator applies at load time has to be compiled in by Set up.
  - Guest memory is host memory at the same addresses. Modules sit at fixed guest bases: `main` 0x7100000000, `sdk` 0x7500000000, `subsdk0..2` 0x7600000000 / 0x7640000000 / 0x7680000000, `rtld` 0x7700000000. A guest pointer can be dereferenced directly from native code.
  - Lifted functions are C functions named `f_<guest address>` that take a `Ctx*`. That struct holds the guest register file: `x[0..30]`, `x[31]` = SP, `v[32]` 128-bit vector registers, TPIDR, and so on (`recomp/include/nxrecomp/ctx.h`). The condition flags (NZCV) live in a local of each lifted function, **not** in the Ctx (see 4.3). Since 0.4.0 most functions also keep x19..x28 in locals (`nvlocal`); functions with a hook site keep them in the Ctx, so hooks see the right values (see 4.3).
  - Since 0.4.0 some hot game functions (19 in main, listed in `recomp/games/fefw/config.py` `inline_replace`) are native C++ routines instead of lifted code. A mod patch inside one of them keeps the lifted function (4.1); a hook site inside one is not reached while the native routine runs (6).
- **Sister ports with compatible mod support:** fefw-recomp (metrist38) and EmblemWeave (XiØN). Mods made for either, and RomFS/IPS mods made for emulators (Eden, yuzu family), are meant to work here. Mod compatibility is a top priority for the owner (section 9).

## 2. The four kinds of mods, from least to most power

| Kind | Lives in | Applied when | Needs Set up again? |
|---|---|---|---|
| RomFS (data, assets, text) | `mods/<name>/romfs/` | Each game start (layered file system) | No |
| ExeFS patches (`.ips`, `.ips32`, `.pchtxt`) | `mods/<name>/exefs/` | Set up, before lifting (compiled into the exe) | Yes, after any add, change or removal |
| Hook sites (`.sites`) | `mods/<name>/exefs/*.sites` (directly in `exefs/`) | Set up lifts the game with them | Yes |
| Code mods (`.dll`) | `mods/<name>/exefs/*.dll` (directly in `exefs/`) | Loaded at each start | No (unless they bring `.sites`) |

Patch files are also found in folders inside `exefs/` (except folders whose name starts with `.`); `.sites` and `.dll` files only directly in `exefs/`.

One mod folder can carry all of these. Folder layout follows the emulators. Any folder up to 4 levels below `mods/` that holds `romfs/` or `exefs/` is a mod: `mods/<name>/romfs`, `mods/contents/<title id>/<name>/romfs`, and pack folders (`mods/pack/<name>`). The search stops at a mod folder, so a mod inside another mod's folder is not a mod of its own. A 16-digit folder named after another title is skipped.

**On / off:**
- A name starting with `-` or `_` switches the folder off; `.` hides it.
- Each part can also be switched on or off in the mod's own `mod.ini` (`romfs = on|off`, `exefs = on|off`; `1`/`0`, `true`/`false` and `yes`/`no` work too; a missing file or line means on). Three places write it: the game's title-screen **DLC / Mods** menu (`[fefw] mod_menu`, on by default), the launcher's Mods page, and a hand edit.
- `mod.ini` on/off never renames folders, so a pack stays usable on an emulator. The launcher renames in two cases: switching a part on for a `-name`/`_name` folder gives it its plain name back, and reordering adds `NN-` prefixes (7).
- What each change needs: RomFS and DLL changes take effect at the next start. Switching a patch mod's `exefs` on or off, or reordering a patch mod (the patch stamp includes the mod's folder name), needs Set up again. Hiding a `.sites` mod with a `.` prefix also drops its sites, so a build is due; `-` and `_` keep them.
- Switching a `.sites` mod off (in `mod.ini` or with a `-`/`_` folder name) needs only a restart: Set up keeps its sites, which pass through with no hook attached. Removing the mod builds again.

## 3. RomFS mods (data)

- **Layering:** files are laid over the game's RomFS (LayeredFS style). A file at the same path replaces the game's; a new path is added. Names match ignoring ASCII case by default (`[fs] mod_name_case = ignore`; `exact` copies Eden, where a wrongly cased folder becomes a separate folder the game never opens).
- **Two mods with the same file:** `[fs] mod_priority = first` (default, as Eden and the yuzu family) uses the mod whose folder path sorts **first by name bytes**, so `A` comes before `a`. `last` is the pre-0.3.3 rule. Each clash is logged as `romfs: <path> is in two mods: <folder> is used`. The launcher's Mods page lists clashes and can reorder mods by renaming top-level folders to `NN-name`, the order emulators also use.
- **No merging:** two mods that change the same file do not merge. The owner's answer to that request (#276) was dedicated merge tools such as ReWeaver, or a compatibility patch. Code mods can merge edits with `edit_file` instead (5.3), which is the supported way for two mods to add rows to one table.
- **Prescan:** RomFS and mod folders are scanned on threads at start (`[fs] prescan`). A mod's files are read like the game's own.
- **Stale offsets:** `[memory] unmapped_access = zero` (default) makes reads of unmapped low memory (below 4 GiB) return 0 and drops writes, as the yuzu-family emulators do. Some emulator mods follow stale table offsets that this would otherwise crash on. `[memory] unmapped_reserve_mb` (default 64) keeps host allocations out of the low addresses such offsets point at. `[memory] unmapped_eden` (A/B, off) extends the zero answer to every address, as Eden does.

## 4. ExeFS patches and hook sites (compiled in by Set up)

### 4.1 Patches (`.ips`, `.ips32`, `.pchtxt`)
- **Only `main` is patched.** IPS files count when their file name is main's build ID; `.pchtxt` counts when its `@nsobid` matches (a prefix of the 32-byte ID with the rest zero, as Atmosphère matches). Patches for other modules or other versions are skipped.
- **pchtxt parsing:** read as EmblemWeave reads it (IPSwitch syntax: `@nsobid-`, `@flag offset_shift`, `@enabled` / `@disabled` blocks, `@stop`, endianness lines, quoted strings or hex). Lines before the first `@enabled` / `@disabled` apply. IPS offsets, and pchtxt addresses, count from the NSO header: Set up subtracts 0x100 from both, so a pchtxt written in memory offsets needs `@flag offset_shift 0x100`. A patch offset below 0x100 leaves the mod out.
- **Where they apply:** Set up applies patches to the plain `exefs/main` before lifting. Code patches therefore become compiled C++, and data patches are loaded by the runtime.
- **Code caves:** a patch may write into the padding after `text` or `rodata`, up to the next page. Set up grows the segment, moves later segments up, fixes the header and lifts the cave's code. The lifter finds cave code by the `B`/`BL` that reach it, so enter a cave by a branch from a patch. Two mods writing the same padding is not "last wins": the later mod is left out whole, with a note.
- **Patch order:** later mods win where two write the same bytes (Set up notes each overwrite). `[mods] exefs_order = lower` (default, by name ignoring case) or `eden` (by name bytes, as Eden's `PatchExeFS`).
- **Mods left out:** a patch may not touch an instruction that has a site in `main.sites` (any kind but `noinline`) or in another mod's `.sites`. A patch outside main's text, rodata and data (plus the cave padding) is not applied either. In both cases that mod is left out whole, with a note naming the reason. A mod whose patch file cannot be read or parsed is also left out whole. The others still apply, and the game's log lists at each start which mods' patches are in the build.
- **Patched functions are lifted plainly:** a function holding patched bytes is lifted without the flags, temporaries (`tregs`) and callee-saved (`nvlocal`) optimizations, because hand-written patch code need not keep the AAPCS64. It runs as on an emulator, a little slower.
- **Native routines (0.4.0):** a patch anywhere inside a function the build replaces with a native routine keeps the lifted function, so the patch takes effect. Before 0.4.0, a patch past the replaced routine's first four instructions was silently ignored.
- **Rebuild trigger:** the patched bytes are part of the build stamp, so adding, changing or removing a patch makes the launcher say a build is due (the Play page says the build is out of date; the Mods page shows "Needs a build" with **Build now**).

### 4.2 Hook sites
- **What a site is:** a hook point in lifted code. The lifter emits a call at the site; the runtime looks up hooks registered for that address. The base game's sites are in `recomp/games/fefw/main.sites`: about 180 `inline`, 3 `midhook` and 3 `entryhook` today, each commented with what it is for.
- **Unlisted addresses:** a site that is not listed is never reached, whatever a mod registers there. The runtime warns in the log, and the launcher (since #327) shows "hooks at places this build lacks".
- **A mod's own sites:** a mod lists them in `exefs/<any name>.sites`. Only the kinds `inline`, `midhook` and `entryhook` are allowed (other kinds are skipped with a warning, as the three ports agreed). Kind names are lower case. The file must carry an `@nsobid <id>` line (a space, not the `@nsobid-` of a pchtxt). Set up stops with a message naming the file and line for a file without one, or for a line that is not `<kind> <hex address>` with an address in main; lines are checked before the build ID is compared, so this applies to files for another build too. Otherwise a file for another build ID is skipped. An address in main's range but outside its code stops Set up when it writes the site list. Example (the second address is a placeholder):
  ```
  @nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77
  midhook 0x7100e1d03c      # comment
  entryhook 0x7101234560
  ```
  Set up lifts main with `main.sites` plus every installed mod's sites. Installing, updating or removing such a mod makes the build due. For each mod `midhook`, Set up prints a note when the flags are read before they are set again after the site (the flags rule, 4.3).
- **Missing sites at start:** the runtime compares the installed mods' `.sites` with the list main was built with (`ObeliskChamber.sites` next to the exe). A mod whose sites are missing is named on screen, marked "needs Set up" in the game's Mods menu, and shown that way in the launcher.
- **Cost:** a site costs a call at that instruction even with nothing attached. Avoid placing sites in very hot inner loops unless needed.
- **Sites are main-only.** `sdk` / `subsdk` code cannot be hooked by a mod today.
- **Native routines (0.4.0):** a site inside one of the functions in `inline_replace` (`recomp/games/fefw/config.py`) is reached only when the native routine hands the call back to the lifted original (each one does that for some inputs), not on its own fast path. Unlike a patch, a site does not make Set up keep the lifted function. An `entryhook` (or a midhook at the entry) on one of those functions makes the lift fail (program.py's `NX_ORIG needs a plain single-entry function` check), so Set up stops. Check that list before choosing a site. Several routines can be switched back to the lifted code with an environment variable (`FEFW_HLE_*=0`, see `game-build/fefw/src/fefw_hle.cpp`), but players won't have that set.

### 4.3 The three hook kinds and the flags rule (`nxrt/hooks.h`)
- **`inline`:** `fn(c, addr, user)` runs before the instruction at `addr`. It can read and change registers (for example replace `s1` before a clamp). Every inline hook at a site runs.
- **`midhook`:** `int fn(c, addr, user)` runs before the instruction. Returning nonzero means "handled": the lifted function returns at once, so the hook must leave registers as a return would (x0 result, sp, callee-saved). A midhook can also run the rest of the function itself with `call_guest(c, <site>)`, using the `f_<site>` copy the lifter makes.
- **`entryhook`:** the same, at a function's first instruction. Returning nonzero **replaces the whole function** with native code. This is the main tool for native rewrites.
- **Chains:** several hooks may share an address and run in registration order. Inline hooks all run; for midhook and entry hooks the chain stops at the first nonzero.
- **Flags rule:** NZCV are not in the Ctx, so hooks must never read or set `c->N/Z/C/V`.
  - A midhook that runs the rest of the function itself starts it with stale flags.
  - Such a site must be where flags are set again before anything reads them: right after a `bl`/`blr`, or at `cmp`/`tst`/`subs`/`adds`/`ands`/`fcmp`.
  - It must never sit between a compare and the `b.cond`/`csel`/`cset`/`ccmp` that uses it.
  - Inline hooks, and midhooks that continue or return handled, are safe anywhere.
- **Callee-saved registers (0.4.0, `nvlocal`):** most lifted functions keep x19..x28 in locals and never store them to the Ctx. A function with a site or hook keeps them in the Ctx, so `c->x[19..28]` are right inside a site hook. A `make_function` callback reached through a function pointer, or `on_frame`, must not read its caller's x19..x28 from `c`: they may hold an outer function's values. Use the arguments (`x0..x7`) and memory.

## 5. Code mods (DLLs): the NxModApi (version 6)

A DLL in `exefs/` exports:
```c
extern "C" __declspec(dllexport) int nxmod_init(const NxModApi* api, const char* mod_dir);   // required
extern "C" __declspec(dllexport) int nxmod_early(const NxModApi* api, const char* mod_dir);  // optional (v3)
```

- **Loading:**
  - DLLs load when play mode starts, in mod order (mod folders by name ignoring case; DLLs in one folder sorted by file name), with `LoadLibraryExW` (`LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | DEFAULT_DIRS`). A helper DLL beside the mod's DLL is found.
  - A DLL without `nxmod_init` is unloaded.
  - `[fs] dll_mods = false` turns all DLL loading off.
  - DLLs run with the game's full rights, so players should install only mods they trust.
- **`nxmod_early`:** runs right after load, before the game's file system exists and before the game is in memory. Only `log`, `edit_file`, the v3 helpers and `get_interface` may be used there. File edits are applied when the game's file system is built, before `nxmod_init`, so a mod that edits data must check the game version in `nxmod_early`.
- **`nxmod_init`:** runs once, at the game's first frame boundary on the main thread, after the modules are mapped and relocated. A good place to verify the build, for example by checking bytes at known addresses.
- **Declining:** returning nonzero from either function declines the mod (a mod declined in `nxmod_early` never gets `nxmod_init`). All its hooks, frame callbacks, file edits that have not run yet and panels are withdrawn (edits already applied when `nxmod_init` declines stay for that run), and functions it made answer 0. The DLL itself stays loaded.
- **Versioning:** plain C ABI, so any compiler works. The table only grows. A mod checks `api->version >=` the version it was written for, and `api->size` before reading a later member. Each mod gets its own copy of the table, which `log` uses to name it.

### 5.1 Members by version
| Ver | Member | What it does |
|---|---|---|
| 1 | `version, size, game_id ("fefw"), main_base` | Identity |
| 1 | `log(api, level, text)` | Log under tag `mod`, naming the mod. Levels: 0 error, 1 warn, 2 info, 3 debug |
| 1 | `hook_inline / hook_mid / hook_entry(addr, fn, user)`, `hook_remove(id)` | Hooks at lifted sites (4.3). Returns an id, 0 on failure |
| 1 | `call_guest(c, addr, args, nargs)` | Call any lifted function with x0..x7 and get x0 back. Only from a hook or `on_frame`, with the Ctx it was given. Runs below c's SP, and every register of c is restored. The function must return normally (a guest C++ exception escaping is not caught) |
| 1 | `is_mapped(addr, size)`, `is_function(addr)` | Safety checks before touching memory or calling |
| 1 | `on_frame(fn, user)` | Once per presented frame, on the main thread, with its Ctx (the game's frame boundary) |
| 2 | `make_function(fn, user)` → guest address | A native function the game can call wherever it keeps a function pointer (vtable slot, callback). Arguments in `c->x[0..7]`, result in `c->x[0]`. A fixed number exist per run |
| 2 | `make_writable(addr, size)` | Lifts write protection on guest read-only data (vtables, constants) |
| 3 | `edit_file(path, fn, user)` | Edit a game data file as the FS is set up: get its bytes (game's, or a RomFS mod's replacement, after earlier editors) and `replace()` them. Must be called from `nxmod_early`. `.zst` files arrive compressed. Files over 256 MiB are not offered; missing files are not created |
| 3 | `mod_count / mod_folder(i)` | The installed mods' folders, in applied order |
| 3 | `read_file / write_file(path, ...)` | Host files by UTF-8 path. Writes go through a temp file |
| 3 | `zstd_decompress / zstd_compress` | For the game's `.zst` data |
| 3 | `alloc / free_mem` | For mods built without a C runtime |
| 4 | `open_list(c, item, list)` (union with `add_panel`) | Opens a list screen in the game's own style from a game menu item's confirm handler. Up to 3 tabs; label, value and help per row; left/right/confirm/back callbacks. Fortune's Weave answer codes: 3 close, 13 keep open and redraw, 9 "opened a screen" |
| 5 | `add_panel(title, fn, user)`, `panel_visible()` | A settings panel in the overlay's Mods window (`[gfx] mods_key`, F8) and on the in-game menu's Mods tab, drawn with `NxModUi` widgets (text, checkbox, sliders, button, tree, tooltip) |
| 6 | `get_interface(api, name, version)` | Named interface tables (5.4) |

- **Panel threading:** the panel function runs on the **present thread**, not the main thread, while the game keeps running. It may read guest memory and set the mod's own flags, but never `call_guest` or change game state. Do the work in `on_frame` instead.
- **"Two version 4s":** EmblemWeave's version 4 put `add_panel` where ours has `open_list`. The member is a union, and the runtime tells the two apart by the first argument: a game thread's Ctx means `open_list`, a title string means `add_panel`. Panels written for either port work on both. From v6, a mod asks for the list screen by name (`obeliskchamber.list`), which other hosts answer with NULL.

### 5.2 Patterns that work today
- **Replace a game function natively:** add an `entryhook` site in your `.sites`, register `hook_entry`, do the work in C/C++, set `c->x[0]`, and return 1. To wrap the original instead, do pre-work and return 0 to continue.
- **Change a value mid-function:** an `inline` site, then edit the register in `c`, as the runtime's own frame-rate fixes do on `s0`/`s1`.
- **Skip or rerun part of a function:** a `midhook` that returns 1, or runs the rest with `call_guest(c, site)` after checking the flags rule. The runtime's cutscene-quake fix is the worked example.
- **Redirect a virtual call without a site:**
  1. `make_writable` on the vtable.
  2. `make_function(my_fn)`.
  3. Write that address into the slot.
  4. Optionally call the old target from `my_fn` with `call_guest`.

  The same way adds entries to the game's own menus without any hook site.
- **Per-frame logic:** `on_frame`, reading and writing game objects directly. Pointers are host-usable; check `is_mapped`.
- **Data changes that combine across mods:** `edit_file` from `nxmod_early`. Several mods edit the same table in turn, each seeing the previous result. The runtime's own edits run first (runtime edits for graphics detail and message files).
- **Settings UI:** `add_panel` for F8/menu panels, or an `open_list` screen from a hooked menu item for an in-game-style options page.
- **A mod's own files:** use `mod_dir` plus `read_file`/`write_file`. To read files other mods ship, walk `mod_folder(i)`.

### 5.3 How far "native" can go (the runtime's own features as a reference)
The runtime's game module (`runtime/games/ObeliskChamber/`) uses the same machinery the mod API exposes, so it shows what is possible. Most features below are a site plus native code; `_detail` and `_msg` are file edits (as `edit_file`), and `_saveslot`, `_modmenu`, `_optmenu` and `_sysmenu` mostly rewrite vtable slots of the game's menus (as `make_writable` plus `make_function`):
- frame-rate unlocks with per-frame amounts kept at real speed (`_play`, `_frame`, `_realstep`);
- ultrawide output (`_wide`);
- camera speed (`_camera`, built from the Camera Speed code mod);
- hub NPC count (`_crowd`, from moistman7's change);
- graphics-data edits in memory (`_detail`, via runtime file edits);
- new message text in the game's message files (`_msg`);
- a full settings screen built from a second copy of the game's Options screen (`_optmenu`, `_sysmenu`);
- save slots around the game's single save (`_saveslot`);
- a title-screen mod menu (`_modmenu`);
- mouse controls (`_mouse`);
- controller prompts (`_prompts`).

A mod can do the same things from a DLL plus a `.sites` file. The difference is that the runtime's sites ship in `main.sites`, while a mod's are lifted in by Set up.

### 5.4 Named interfaces (v6; `runtime/docs/MOD_INTERFACES.md`)
- **Names:** ASCII, case-sensitive, `<owner>.<name>` (segments `[a-z0-9-]`, at most 127 bytes).
- **Tables:** start with `uint32_t size, version` and grow only at the end. A table at version N also answers requests for older versions. `version 0` means "any". Unknown, invalid or incompatible names return NULL (a mod must not treat that as fatal). Lookups work from any thread or phase, and tables stay valid for the run.
- **Answered here:** `nxp.nxmod` v1, which is the NxModApi itself (the bridge Trinity uses to reach hooks, guest calls, memory and file edits), and `obeliskchamber.list` v1 (`open_list`).
- **Shared but not answered by the host:** `nxp.ui`, `nxp.settings`, `nxp.files` and `nxp.frame` are names agreed across the three ports. This host does not answer them itself; Trinity's adapter builds them from the table.
- **Prefixes:** `emblemweave.*`, `fefw-recomp.*` and `obeliskchamber.*` are host-only. A host never synthesises another host's names.

## 6. What mods cannot do today (the open frontier)
- **No graphics access:** there is no render, Vulkan or post-process API. A mod cannot read scene depth, add a pass or capture the processed frame. Photo Studio (Faendra, discussion #249, issue #278) shipped a patched `fefw_rt.dll` for this and broke on 0.3.4. The owner asked XiØN to look at Trinity providing render hooks; **that waits on XiØN** (owner decision, Dec 5). Don't design it in the runtime until then.
- **No audio or input API, and no hooks outside main:** a mod polls input itself (for example the F8 key) or hooks the game's own input code in main. Hook sites exist only in main.
- **Hooks in native routines:** sites inside the functions the build replaces with native code (`inline_replace`, 0.4.0) are reached only on the lifted fallback path, and an entry hook there fails the build; see 4.2.
- **No hot reload:** DLLs load once per start, and `.sites` or patch changes need Set up.
- **Partial crash attribution:** a crash in a mod's DLL is named by the launcher only if the crash report's top frame is in that DLL (#327).
- **Threads:** a mod may make host threads, but guest calls are only safe on the thread and Ctx a hook or `on_frame` gives it.
- **Function-pointer slots run out:** `make_function` slots are a fixed number per run.

## 7. Tools around mods (launcher and runtime)
- **Launcher Mods page:**
  - lists mods in the game's order, with parts, sizes and RomFS clashes;
  - per-part on/off (`mod.ini`), reorder (`NN-` prefixes), delete, open folder;
  - **install from archive or folder:** `.zip`/`.7z`, with a preview, size caps and NTFS-safe names; a replaced mod keeps its `mod.ini`, and inner variant mods are offered separately;
  - "Needs a build" and **Build now** for patch or sites mods;
  - **Browse:** GameBanana, off until the player ticks it in the launcher's Settings (`mods_browse`), plus an optional curated list (`mods_registry` URL, empty by default). GameBanana downloads are not hash-checked (it gives no checksum); a list entry with `sha256` is;
  - **Check for update** for mods installed from Browse.
- **Per-run results (since #327):** the runtime writes `ObeliskChamber_mods.json` (`[fs] mod_status`) after DLLs load and after they start. Per DLL it records: started (N hooks), load error (Windows code: 126 = a dependency is missing, often the VC++ runtime; 193 = not 64-bit; 127 = a DLL it uses lacks a function it needs), not a code mod, declined (code), and hooks at missing sites. It also lists mods whose `.sites` this build lacks. The Mods page shows this per mod after a run.
- **Log:** `ObeliskChamber.log` lines under tags `mods` and `mod`: loads, starts with hook counts, declines, sites missing, file edits ("`<mod>: <path> edited (a -> b bytes)`"), and RomFS clashes.
- **Overlay:** F8 shows the Mods window (only when a mod added a panel; until then the key reaches the game and any mod that polls it); F1 shows the runtime menu.
- **Trinity (XiØN, MIT):** a shared plugin layer for the three ports. The launcher Trinity page, bundled `Trinity.dll` and in-launcher updates are PR #256, which did not ship in 0.4.0 and is still open. Trinity.dll needs the VC++ runtime; the owner's stance is to leave that dependency as is. Trinity 0.3.0 has not been run on current master, and Trinity's catalog still lists this port's mod API as version 5 (it is 6).
- **RecompLauncher support:** `recomplauncher.json` (PR #339, start changed in #379) declares `{install}/mods` as the mods folder and an "Open the mods folder" action. Mods still go in this port's own layout; RecompLauncher's own mod formats are not used.

## 8. Making a code mod: practical notes
- **Finding addresses:** game addresses for update 131072 come from your own analysis of your own dump. `main.sites` comments name many functions and offsets the runtime already uses. Decompiled game code must never go into the ObeliskChamber repo. A mod's own repository is its author's business, but keep the same caution about distributing game data.
- **Build target:** x64 Windows DLL, any compiler. Include `nxrt/mod_api.h` (it includes `nxrecomp/ctx.h` for `Ctx`). Export `nxmod_init` (and `nxmod_early` if editing files).
- **Verify the build in `nxmod_init`:** check `api->game_id`, then a few known bytes at fixed addresses. Return nonzero on a mismatch, so a different game version declines cleanly instead of crashing. A mod with `edit_file` edits checks in `nxmod_early` instead (5).
- **Registers:** integer and pointer arguments are in `c->x[0..7]`; float and vector arguments and results are in `c->v[...]` (AAPCS64), for hooks and `make_function` alike.
- **Version checks:** test `api->version` and `api->size` for every member past v1. For EmblemWeave and fefw-recomp compatibility, stick to v1–3 plus panels, and use `get_interface` for anything newer.
- **If you need sites:**
  - ship a `.sites` beside the DLL with the `@nsobid` line;
  - tell players Set up must run after install or update (the launcher shows "Needs a build");
  - pick midhook sites by the flags rule (4.3);
  - don't put a site on an instruction another mod's IPS patches.
- **Testing:** read `ObeliskChamber.log` (`mods:` lines) and the launcher's per-mod result lines. The owner's rule for the recomp's own performance tests is **no mods in any test**, so mod testing is separate from perf runs.

## 9. House rules that apply to modding work
- **Mod compatibility comes first:** mods made for fefw-recomp, EmblemWeave and emulators must keep working. Extra features are fine; removing or changing behaviour is not.
- **Eden parity:** handle mods exactly as Eden does wherever possible. Each parity change ships off by default until A/B'd; Eden's buggy behaviours are copied, with a warning.
- **The shared mod standard:** owner, metrist38 and XiØN, in fefw-recomp issue #165 and XiØN's Trinity repo. Nothing gets locked in, and no mod API change starts, before XiØN's input.
- **No runtime dependency on third-party mods:** the runtime must not depend on someone else's mod. Help mod makers port (for example Photo Studio), but offer alternatives rather than porting a mod's runtime changes into the runtime.
- **The owner's own game mods** (Balor's Rage, Create New Class, the Kai character mod) ship as mods (DLL or IPS), never as lines in `main.sites` or as part of a release. The exception so far: Camera Speed was built into the runtime in 0.4.0 (#317) as the settings `[fefw] camera_speed_pad` and `camera_speed_mouse` (`ObeliskChamber_camera.cpp`).
- **Repo rules:**
  - no game files, decompiled code, dumped data or game text in the ObeliskChamber repo;
  - credit any borrowed technique (commit, PR and code comment);
  - GPL-3 code from fefw-recomp, EmblemWeave and Eden can be ported with credit;
  - closed-source projects (Dark Emblem): ideas only, never code, and never decompile their binaries;
  - Trinity is MIT, so keep its licence and credit.
- **Where the work goes:** new runtime capabilities for mods (a new interface, more sites, a render hook) are runtime changes. They are made in the main ObeliskChamber project, behind a switch and reviewed. The modding project designs, writes and tests mods against the API as it is, and drafts proposals for new interfaces.

## 10. Quick reference: settings that affect mods
| Key | Default | Meaning |
|---|---|---|
| `[fs] mods` | `mods` | The mods folder for RomFS and DLL mods. Set up and the launcher always use `<game folder>/mods`, so patches and sites in a folder set here by hand are not applied |
| `[fs] mod_priority` | `first` | Which mod's RomFS file wins (Eden order) |
| `[fs] mod_name_case` | `ignore` | `exact` = Eden's exact-name matching |
| `[fs] dll_mods` | `true` | Load code mods |
| `[fs] mod_status` | `true` | Write `ObeliskChamber_mods.json` for the launcher |
| `[mods] exefs_order` | `lower` | Patch order (`eden` = name bytes); read by Set up |
| `[fefw] mod_menu` | `true` | Title screen "DLC / Mods" menu |
| `[gfx] mods_key` | `F8` | Key for the Mods window of mod panels |
| `[memory] unmapped_access` | `zero` | Unmapped reads give 0, writes dropped (emulator-like) |
| `[memory] unmapped_reserve_mb` | `64` | Low MiB kept free of host allocations, so stale offsets read 0 |
| `[memory] unmapped_eden` | `false` | The same at every address, as Eden |

Full rows: `runtime/docs/CONFIG.md` ("Mods and mod compatibility"); player guide: `docs/SETTINGS_GUIDE.md` (mods section).
