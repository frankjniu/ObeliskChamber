# Configuration reference

Every setting of the game and the runtime, grouped by what it is about. This file is the index and the rules; the keys themselves are in one file per topic under [config/](config/), each small enough to read whole. For the settings worth changing day to day, start with [docs/SETTINGS_GUIDE.md](../../docs/SETTINGS_GUIDE.md). Logging, profiling, measurement and test keys are in [CONFIG_DEV.md](CONFIG_DEV.md).

Settings come from an ini file and from environment variables. The lookup order for a key is: environment variable, then ini value, then the default in the code. The runtime loads `nxrt.ini` from the working directory unless `NXRT_INI` or `InitOptions.ini_path` names another file; a missing file is not an error. Each key read is logged at Info level under the tag `config` with its value and its source (`env`, `ini` or `default`).

Rules:

- Section and key names are case-insensitive.
- Ini syntax: `[section]` lines, then `key = value`. A `;` or `#` that follows whitespace starts a comment. A quoted value is taken verbatim.
- The environment variable for a key is `NXRT_` plus the upper-case section, an underscore, and the upper-case key, with every non-alphanumeric character replaced by `_`. Example: `[diag] watchdog_seconds` is `NXRT_DIAG_WATCHDOG_SECONDS`. An environment variable that is defined but empty counts as not set (the ini value or the default is used); to make a text key empty, set it to empty in the ini.
- Integers accept decimal and `0x` hex. Booleans accept `1`/`0`, `true`/`false`, `yes`/`no`, `on`/`off`. Doubles must parse completely. Text that does not parse keeps the default.
- About 20 s after the first frame, the log gets a warning (`config:`) for every ini line that has no effect: a key in the wrong section (the warning names the section where the game reads it) or a key that is not known (misspelt). Known keys are the ones the code reads by name plus the rows of the topic files under `config/` and of CONFIG_DEV.md (`cmake/config_keys.cmake` lists them at build time, and warns about a key the code reads that none of them has), so a known key that is read only in some modes or scenes is not warned about. A key the code reads through a variable has to be listed in a topic file to count as known.

- The topic files group keys for reading only: a key keeps its ini section (`[nvn]`, `[gfx]` ...) whatever topic it is listed under.
- **Kind** says what a key is for. *Setting*: a choice a player or the menus make. *Tuning*: a size, count or time with a tuned default. *Off switch*: a fix or speed-up that is on by default; turning it off brings back the older path, for a bug report or an A/B. *A/B*: off by default until measured. *A/B, no gain*: measured without a gain, to be removed. *Experimental*: off by default and offered to players in the launcher's Settings > Experimental tab and the F1 menu's Experimental tab; each one has an entry in [experimental.json](experimental.json) (who it is for, the GPU vendors it was meant for, what it was tested on), and the runtime build checks that the two lists match (against the Experimental rows of every topic file). Turning one off there removes the key, so its default applies again.

## Topic files

| File | Topic | What it covers | Size |
|---|---|---|---|
| [files-and-log.md](config/files-and-log.md) | Files, folders and the log | Where the game, its mods, saves and caches live, and what gets logged. The launcher writes the folder keys at Set up. | 7 KB |
| [mods.md](config/mods.md) | Mods and mod compatibility | How RomFS and code mods are found, ordered and matched, and the switches that copy Eden's handling for mods made on emulators. | 10 KB |
| [game-options.md](config/game-options.md) | Fortune's Weave: picture, game options and menus (also the graphics presets, what the menus change live, ultrawide) | The game's own options: output and render size, quality, the extra menu entries, saves. Most are in the launcher, the F1 menu or Recomp Options. | 27 KB |
| [frame-rate.md](config/frame-rate.md) | Frame rate, pacing and latency | Gameplay frame rate, the frame limiter, low latency and how frames are queued. | 15 KB |
| [display.md](config/display.md) | Window, display, HDR and picture | The window, the swapchain, the overlay, HDR and the colour controls. Several of these sections are written to `controls.ini` by the menus. | 16 KB |
| [upscaling.md](config/upscaling.md) | Upscaling and frame generation | DLSS, FSR, XeSS and the built-in TAAU, and frame generation. | 16 KB |
| [shaders.md](config/shaders.md) | Shaders and pipeline builds | The translated shader cache, pipeline prewarm and the pipeline build before play, and how background compiling is paced. | 28 KB |
| [textures.md](config/textures.md) | Textures and texture streaming | How ASTC textures are transcoded, uploaded, streamed in and kept in video memory. | 46 KB |
| [gpu-memory.md](config/gpu-memory.md) | GPU memory pools and video memory | How the game's memory pools reach the GPU (imports, device-local copies), video memory limits and defragmentation. | 19 KB |
| [render-thread.md](config/render-thread.md) | Render thread and GPU submission | How the game's NVN commands are replayed into Vulkan: barriers, caches, compute and submission. Defaults are tuned; most exist to switch a path off for a bug report. | 32 KB |
| [gpu-vendors.md](config/gpu-vendors.md) | GPU vendor compatibility | Switches that only matter on one vendor's GPUs (Intel, AMD, NVIDIA), and opt-ins for testers. | 8 KB |
| [cpu-threads.md](config/cpu-threads.md) | CPU, threads and scheduling | How the console's cores and the game's threads map onto your CPU, waits and spins, and thread priorities. | 9 KB |
| [system-memory.md](config/system-memory.md) | System memory | The game's heap, the memory limits sized to your PC, and write tracking. | 6 KB |
| [audio.md](config/audio.md) | Audio and movies | Sound output and the game's movie and video decoders. | 15 KB |
| [input.md](config/input.md) | Input and play mode | Mouse, Joy-Con 2 mouse emulation and the play-mode window. | 7 KB |
| [services.md](config/services.md) | Console identity and services | What the game is told about the console, the user and the title. Defaults match the game; there is rarely a reason to change them. | 7 KB |
| [controls-ini.md](config/controls-ini.md) | Play settings in `controls.ini`: menu keys and aliases, keyboard keys, controller sticks, window modes | These keys are in `controls.ini` (the play settings file), not in ObeliskChamber.ini. | 6 KB |
| [env-vars.md](config/env-vars.md) | Environment variables read directly (`getenv`) | These variables are read with `getenv`, outside the key lookup. | 5 KB |

## Finding, adding and changing a key

- Find a key's row without opening every file, section then key, in single quotes so the backticks stay literal: ``grep -rnF '| `fs` | `prescan` |' runtime/docs/config/`` (PowerShell: ``Select-String -SimpleMatch -Path runtime\docs\config\*.md -Pattern '| `fs` | `prescan` |'``), or search for the key's environment variable name. Logging, profiling, measurement and test keys are in [CONFIG_DEV.md](CONFIG_DEV.md).
- A new key gets a row, in the table's column order, in the topic file it belongs to. The build reads every `.md` file in `config/`, so a new topic file needs no build change; add it to the table above.
- A key players may change also goes in [docs/SETTINGS_GUIDE.md](../../docs/SETTINGS_GUIDE.md).
