// SPDX-License-Identifier: GPL-3.0-or-later
// Run record for tests (docs/TESTING.md): one JSON-lines file per run that says what the run was, what the game and the runtime did, and
// how the run ended, so a test tool reads one file instead of searching the log. All of it is off by default; `[dev] profile = test` turns
// the set on (config.h).
//
//   [diag] run_events = <file>     the event file (relative: to the working folder). Line 1 is the manifest (build, CPU, RAM, Windows,
//                                  ini, every setting given by the ini, the environment or a profile); then one line per event; the
//                                  last line is the exit summary. Each line: {"t":<s since start>,"f":<frames presented>,"k":"<kind>",...}
//   [diag] event_ring = <n>        keep the last n events in memory (even without a file) and add them to the crash, freeze and
//                                  GPU-fault reports ("last events" section). 0 = off.
//   [diag] telemetry_s = <s>       a "tel" event every s seconds: process and system CPU, CPU clock, free RAM, and on NVIDIA (NVML, loaded
//                                  at run time from the driver) GPU clocks, temperature, power, use and throttle reasons. 0 = off.
//   [diag] hitch_stacks_ms = <ms>  while a frame is in progress for longer than this, the host stacks of every registered thread are
//                                  captured once ("hitch_stacks" event), whatever the cause. 0 = off. At most one capture per
//                                  [diag] hitch_stacks_gap_s (2) and [diag] hitch_stacks_max (200) per run.
//   [diag] frame_csv = <file>      one line per presented frame: frame, time, frame ms, draws, render-thread replay/idle/present ms, the
//                                  game's GPU sync waits. "" = off.
//   [diag] watch = <list>          guest values watched every frame, `name@ADDR[>OFF...][:type]` separated by ';' (ADDR and OFF hex; each
//                                  `>OFF` reads a 64-bit pointer there and adds OFF; type u8 u16 u32 u64 i32 f32, default u32). A change
//                                  is a "watch" event; test scripts test the value as `watch:<name>` (tt_script.h). For game state no
//                                  hook names yet (chapter, map, menu): addresses are found on a PC (`@peek`) and kept in the test ini.
//   [diag] log_events = <tags>     Info lines of these log tags (comma list) also become "logline" events (save slots, file commits, movies).
//   [diag] file_events = 1         an "io" event for every file the game opens (path, thread), to see what a load reads, in order.
//
// Other parts of the runtime add events through runlog_event (loads, hitches, scenes, saves, screenshots, movies, errors, the GPU).
#pragma once
#include <cstdint>
#include <string>

namespace nxrt {

// True when an event would go anywhere (file or ring). One relaxed atomic load: call it before formatting an event.
bool runlog_on();
// Reads the keys, opens the file, writes the manifest, starts the telemetry and hitch-stack threads. Called by init() after the config,
// the log and the crash handler are up. Idempotent.
void runlog_start();
// One event. `fields` is the inside of a JSON object without braces (`"n":3,"s":1.25`), or null/empty. Thread safe; never logs.
void runlog_event(const char* kind, const std::string& fields = std::string());
// A JSON string literal, quoted and escaped (control characters as \u00XX).
std::string runlog_str(const std::string& s);
// The exit summary, written once: why the run ended, the exit code, frames, uptime, error/warning counts, peak memory, loads, hitches and
// (when `safe`) every gauge. `safe` = false on a crash or freeze, where another thread may hold a lock the gauges need; the file write then
// only happens when its lock is free.
void runlog_end(const char* reason, int exit_code, bool safe, const std::string& detail = std::string());
// The ring as text, oldest first, for the crash report: reads without taking a lock (a line being written may show torn).
std::string runlog_ring_text();
// [diag] file_events: true when every file open and RomFS read becomes an event ("file", "read"). One relaxed load.
bool runlog_file_events();
// The value of a [diag] watch entry as last read (every presented frame); false when unknown or unreadable.
bool runlog_watch_value(const std::string& name, double* v);
// Events of this kind so far in this run (0 when the run record is off); test scripts test it as `events:<kind>`.
uint64_t runlog_event_count(const std::string& kind);
// Called by diag_frame_tick for every presented frame (frame CSV). Cheap when the CSV is off.
void runlog_note_frame();
// The GPU the device was made on (vk_device.cpp): name, vendor, driver name and version text as the driver gives them.
void runlog_gpu(const std::string& name, uint32_t vendor_id, uint32_t device_id, const std::string& driver_name, const std::string& driver_info,
                uint32_t driver_version, uint32_t api_version, uint64_t vram_bytes);

}  // namespace nxrt
