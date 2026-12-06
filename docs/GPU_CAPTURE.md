# GPU captures with RenderDoc

A one-frame capture shows what a frame actually does on the GPU: every pass, draw, dispatch and copy, the targets they write and the
time each takes. It answers GPU questions that timings in the log only hint at. This is a developer aid: it is off by default and is not
for play.

**Captures hold game data** (textures, buffers, shaders). Keep them and their reports under `work\` on the PC; never commit them.
`.gitignore` ignores `*.rdc`, and the guard hook refuses to commit one.

## Take a capture

1. Install RenderDoc 1.21 or newer (the in-application API 1.6) on the PC.
2. Start the game with these settings (environment variables or the ini):

   | Setting | Value | Why |
   |---|---|---|
   | `NXRT_GFX_RENDERDOC` | `on` | loads `renderdoc.dll` before the Vulkan instance, so RenderDoc records the frame |
   | `NXRT_GFX_RENDERDOC_DIR` | e.g. `C:\ObeliskChamber-src\work\captures` | where captures go (default: `captures` in the working directory) |
   | `NXRT_MEMORY_LIMIT_GB` | `28` | while RenderDoc writes a heavy frame the game's footprint passes the memory guard (`[memory] limit_gb`, 16 GB for this game by default; a heavy 4K frame needed about 20 GB on the desktop, Dec 5; the PC briefly had no free RAM), which would end the run with no capture. 28 suits the desktop's 32 GB of RAM; on a 16 GB PC, capture at a lower render ratio instead |
   | `NXRT_NVN_PASS_LABELS` | `2` | names each pass (`pNNN WxH cN:format dFormat`), each run of draws by fragment shader (`fs <hash>`) and each dispatch (`cs <hash>`), so the report can group by them |

   Under RenderDoc the game runs at about 4 to 5 fps at 4K (its layer also hides host-memory import, so memory pools are copied
   instead), so a route timed in host seconds goes wrong: presses meant for the title land on boot loading screens, and the game's own
   intro then satisfies `@loaded`. Wait for the title (a long `@sleep`, about 120 s at 4K: `@sleep 120000`, it takes milliseconds), check the log's "cursor
   starts on Continue" (printed when `[fefw] title_continue` is on and the sandbox has a save), and put a `@shot` after the load and before `@capture` to see where the frame is. A 4K capture is several GB (3 to 7 GB on
   Dec 5). Capture runs are for frames, never for timing.

   Pick the upscaler for the question. DLSS and frame generation go through NVIDIA's Streamline and NGX, which RenderDoc may not capture.
   If a DLSS capture fails or replays wrong, use TAAU or DLSS off.
3. Press **F12** (`[gfx] renderdoc_key`) in game. The next presented frame is written as `capture_frame<N>.rdc`. The hotkey is
   handled by the overlay, so a headless run has none; with a debugger attached, Windows uses F12 to break in, so pick another key
   there. A press while the last capture is still being written is ignored (the log says so). In a test script or a
   route, `@capture <name>` takes one at that point as `<name>_frame<N>.rdc`. It waits until RenderDoc has written every frame of it
   (`[gfx] renderdoc_frames`), and fails the run if RenderDoc isn't loaded or its Vulkan layer isn't registered (a portable copy). The run record gets a `capture` event with the path.

RenderDoc's layer hides the Vulkan extensions it doesn't support, so a capture run can take a different path from normal play where one is
missing. The device lines in the log show what was enabled. The log's `gpu_capture` lines say whether RenderDoc loaded and where captures
go.

## Read a capture

`tools/gpu/rdc_report.py` turns a capture into `report.md`, `actions.csv` and `summary.json` (in `<capture>.report\` by default):
totals by kind, every pass in frame order with its targets, its work and its GPU time, then the heaviest passes, fragment shaders and
compute shaders.

```
set RDC_REPORT_CAPTURE=C:\ObeliskChamber-src\work\captures\crowd_frame1234.rdc
"C:\Program Files\RenderDoc\qrenderdoc.exe" --python tools\gpu\rdc_report.py
```

That runs the script with RenderDoc's own Python (checked on the desktop with RenderDoc 1.47, Dec 5: about 15 s for 3,600 actions with
timing). Close the UI when the script has printed its line. A plain Python whose version matches the install's `pymodules\renderdoc.pyd`
also works: `python tools\gpu\rdc_report.py --renderdoc "C:\Program Files\RenderDoc" <capture>`. The standard Windows installer of 1.47
ships no `pymodules`, so there only the qrenderdoc way works.

The GPU times are RenderDoc's `EventGPUDuration`: each action is timed on its own in replay. They show where the work is, not the frame
time in play, because there is no overlap between actions and no async work. Compare two captures from the same machine and settings, not
a capture with a `gpu_stats` frame time.
