// SPDX-License-Identifier: GPL-3.0-or-later
//! Reads and edits the runtime's ini files in the run folder: ObeliskChamber.ini (every key: runtime/docs/CONFIG.md) and controls.ini (the
//! play-mode file the game writes on its first start). The key schema lives in the frontend; this side moves `section.key` values in
//! and out with the careful line editor in ini.rs, so comments and unknown keys survive.

use crate::ini::Ini;
use crate::setup::Paths;
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};

pub const GAME_INI: &str = "ObeliskChamber.ini";
/// The game's settings file before the project was renamed.
const OLD_GAME_INI: &str = "fefw.ini";

/// The game's settings file in a run folder. A folder that has only the old file (fefw.ini) gets a copy under the new name, its log
/// path renamed with it, so the player's settings carry over; the old file is left where it is. The game does the same at start.
pub fn game_ini(dir: &Path) -> PathBuf {
    let new = dir.join(GAME_INI);
    if !new.exists() {
        if let Ok(text) = fs::read_to_string(dir.join(OLD_GAME_INI)) {
            let _ = fs::write(&new, text.replace("fefw.log", "ObeliskChamber.log"));
        }
    }
    new
}
pub const CONTROLS_INI: &str = "controls.ini";

#[derive(Serialize)]
pub struct SettingsDump {
    pub game_dir: String,
    pub game_exists: bool,
    pub controls_exists: bool,
    pub game: HashMap<String, String>,
    pub controls: HashMap<String, String>,
}

#[derive(Deserialize)]
pub struct Edit {
    /// "game" (ObeliskChamber.ini) or "controls" (controls.ini)
    pub file: String,
    pub section: String,
    pub key: String,
    pub value: String,
}

fn load(path: &Path) -> Option<Ini> {
    let bytes = fs::read(path).ok()?;
    Some(Ini::parse(&String::from_utf8_lossy(&bytes)))
}

fn map_of(ini: &Option<Ini>) -> HashMap<String, String> {
    ini.as_ref().map(|i| i.all().into_iter().collect()).unwrap_or_default()
}

fn file_for(dir: &Path, which: &str) -> Result<PathBuf, String> {
    match which {
        "game" => Ok(game_ini(dir)),
        "controls" => Ok(dir.join(CONTROLS_INI)),
        other => Err(format!("unknown settings file '{other}'")),
    }
}

pub fn read(dir: &Path) -> SettingsDump {
    let game = load(&game_ini(dir));
    let controls = load(&dir.join(CONTROLS_INI));
    SettingsDump {
        game_dir: crate::dump::fwd(dir),
        game_exists: game.is_some(),
        controls_exists: controls.is_some(),
        game: map_of(&game),
        controls: map_of(&controls),
    }
}

pub fn write_atomic(path: &Path, text: &str) -> Result<(), String> {
    if let Some(d) = path.parent() {
        fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {}", d.display(), e))?;
    }
    let tmp = PathBuf::from(format!("{}.tmp", path.display()));
    fs::write(&tmp, text).map_err(|e| format!("cannot write {}: {}", tmp.display(), e))?;
    fs::rename(&tmp, path).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("cannot replace {}: {}", path.display(), e)
    })
}

/// Applies edits grouped per file. controls.ini is never created here: the game writes it with its factory bindings on first run.
pub fn apply(dir: &Path, edits: &[Edit]) -> Result<(), String> {
    for which in ["game", "controls"] {
        let mine: Vec<&Edit> = edits.iter().filter(|e| e.file == which).collect();
        if mine.is_empty() {
            continue;
        }
        let path = file_for(dir, which)?;
        let mut ini = match load(&path) {
            Some(i) => i,
            None if which == "game" => Ini::empty(),
            None => return Err(format!("{CONTROLS_INI} does not exist yet. Start the game once so it creates it.")),
        };
        for e in mine {
            ini.set(&e.section, &e.key, &e.value);
        }
        write_atomic(&path, &ini.to_text())?;
    }
    Ok(())
}

/// The ini values setup owns: where the game code, the romfs, the dumped add-on content, the mods, the shader cache and the texture
/// cache are. With no dlc/ in the dump, [aoc] dir is empty: no add-on content.
fn owned(p: &Paths) -> Vec<(&'static str, &'static str, String)> {
    vec![
        ("fs", "exefs", crate::dump::game_path(&p.plain_exefs())),
        ("fs", "main", String::new()),
        ("fs", "romfs", crate::dump::game_path(&p.romfs)),
        ("fs", "mods", crate::dump::game_path(&p.mods())),
        ("aoc", "dir", p.dlc.as_deref().map(crate::dump::game_path).unwrap_or_default()),
        ("nvn", "shader_cache", crate::dump::game_path(&p.spirv())),
        ("nvn", "bc7_cache", crate::dump::game_path(&p.bc7())),
    ]
}

/// The paths setup owns that lie inside the game folder, rewritten relative to it ("exefs", "mods", "shader_cache/spirv", and
/// "nup_dump/..." for an unpacked .nup), as [fs] save_dir already is. For `--prepare` (prepare.rs): RecompLauncher starts
/// ObeliskChamber.exe in the game folder without this launcher, and can move that folder (Manage > Move) without running the
/// setup step again, so absolute paths there would point at the old place. Paths outside the folder (a dump folder elsewhere) stay
/// as they are. This launcher writes them absolute again before its own Play (play_paths_ok), which is harmless.
pub fn relative_play_paths(dir: &Path, p: &Paths) -> Result<(), String> {
    let path = game_ini(dir);
    let Some(mut ini) = load(&path) else { return Ok(()) };
    let prefix = format!("{}/", crate::dump::game_path(dir).trim_end_matches('/'));
    let mut changed = false;
    for (s, k, _) in owned(p) {
        let v = ini.get(s, k).unwrap_or_default().replace('\\', "/");
        let Some(rel) = v.strip_prefix(&prefix) else { continue };
        if rel.is_empty() {
            continue;
        }
        ini.set(s, k, rel);
        changed = true;
    }
    if changed {
        write_atomic(&path, &ini.to_text())?;
    }
    Ok(())
}

pub fn play_paths_ok(dir: &Path, p: &Paths) -> bool {
    let Some(ini) = load(&game_ini(dir)) else { return false };
    owned(p).iter().all(|(s, k, v)| ini.get(s, k).unwrap_or_default().replace('\\', "/") == *v)
}

/// The shipped language tables (`locales\*.ini`), from the package next to the launcher or from the checkout.
fn locale_sources(p: &Paths) -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(tools) = &p.package {
        if let Some(root) = tools.parent() {
            out.push(root.join("locales"));
        }
    }
    out.push(p.repo.join("locales"));
    out
}

/// Copies the language tables the package ships into the run folder, where fefw_rt.dll reads them (`locales\<lang>.ini` next to
/// the DLL). A table already there is left alone: it may be the player's own translation of that language. Only `.ini` files are
/// copied, and only the ones the run folder does not have yet.
pub fn install_locales(dir: &Path, p: &Paths) {
    let target = dir.join("locales");
    for src in locale_sources(p) {
        let Ok(rd) = fs::read_dir(&src) else { continue };
        for e in rd.flatten() {
            let from = e.path();
            let is_ini = from.extension().and_then(|x| x.to_str()).is_some_and(|x| x.eq_ignore_ascii_case("ini"));
            if !is_ini || !from.is_file() {
                continue;
            }
            let Some(name) = from.file_name() else { continue };
            let to = target.join(name);
            if to.exists() {
                continue; // the player's copy, or one this already put there
            }
            let _ = fs::create_dir_all(&target);
            if let Err(e) = fs::copy(&from, &to) {
                eprintln!("[locales] could not copy {} to {}: {e}", from.display(), to.display());
            }
        }
    }
}

/// Writes ObeliskChamber.ini's paths (kept: every other key, and a save folder the player chose). Used by setup and before every Play.
pub fn ensure_play_paths(dir: &Path, p: &Paths) -> Result<(), String> {
    ensure_play_paths_on(dir, p, crate::screen::size)
}

fn ensure_play_paths_on(dir: &Path, p: &Paths, screen: impl FnOnce() -> Option<(u32, u32)>) -> Result<(), String> {
    let path = game_ini(dir);
    let new = !path.exists();
    let mut ini = load(&path).unwrap_or_else(|| {
        Ini::parse("; ObeliskChamber.ini: settings of ObeliskChamber.exe. Every key is described in runtime/docs/CONFIG.md. The launcher writes [fs], [aoc] and [nvn] paths.\n")
    });
    let mut changed = new;
    let _ = fs::create_dir_all(p.mods());
    install_locales(dir, p);
    for (s, k, v) in owned(p) {
        if ini.get(s, k).unwrap_or_default().replace('\\', "/") != v {
            ini.set(s, k, &v);
            changed = true;
        }
    }
    if ini.get("fs", "save_dir").unwrap_or_default().trim().is_empty() {
        let _ = fs::create_dir_all(dir.join("save"));
        ini.set("fs", "save_dir", "save"); // relative to the run folder
        changed = true;
    }
    if new {
        // a first ini: the log next to it, the built-in temporal upscaler, the game's own frame rate
        ini.set("log", "path", "ObeliskChamber.log");
        ini.set("log", "level", "info");
        ini.set("boot", "gfx", "window");
        ini.set("dlss", "upscaler", "taau");
        ini.set("fefw", "fps60", "0");
        // the console's docked 2560x1440 where the screen has room for it, else 1080p or 720p (a Steam Deck gets 720p); only in a first
        // ini, so never over a player's choice (screen.rs; fefw-recomp #159, metrist38)
        ini.set("fefw", "output", crate::screen::output_for(screen()));
    }
    if changed {
        write_atomic(&path, &ini.to_text())?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {

    #[test]
    fn prepare_writes_the_paths_inside_the_game_folder_relative() {
        let dir = std::env::temp_dir().join(format!("oc_relpaths_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let elsewhere = std::env::temp_dir().join("oc_relpaths_dump");
        let p = Paths {
            repo: dir.clone(),
            exefs: elsewhere.join("exefs"),
            romfs: dir.join("nup_dump").join("base").join("romfs"),
            dlc: Some(elsewhere.join("dlc")),
            game_dir: dir.clone(),
            package: Some(dir.join("tools")),
            lighting_edit: false,
        };
        ensure_play_paths(&dir, &p).unwrap();
        relative_play_paths(&dir, &p).unwrap();
        let ini = load(&game_ini(&dir)).unwrap();
        assert_eq!(ini.get("fs", "exefs").unwrap_or_default(), "exefs");
        assert_eq!(ini.get("fs", "romfs").unwrap_or_default(), "nup_dump/base/romfs");
        assert_eq!(ini.get("fs", "mods").unwrap_or_default(), "mods");
        assert_eq!(ini.get("nvn", "shader_cache").unwrap_or_default(), "shader_cache/spirv");
        assert_eq!(ini.get("nvn", "bc7_cache").unwrap_or_default(), "shader_cache/bc7");
        assert_eq!(ini.get("fs", "save_dir").unwrap_or_default(), "save");
        // outside the game folder: left absolute
        assert_eq!(ini.get("aoc", "dir").unwrap_or_default(), crate::dump::game_path(&elsewhere.join("dlc")));
        let _ = fs::remove_dir_all(&dir);
    }
    use super::*;

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("fefw-loc-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn paths_with(repo: &Path, game: &Path) -> Paths {
        Paths {
            repo: repo.to_path_buf(),
            exefs: repo.join("exefs"),
            romfs: repo.join("romfs"),
            dlc: None,
            game_dir: game.to_path_buf(),
            package: None,
            lighting_edit: false,
        }
    }

    #[test]
    fn a_first_ini_fits_the_output_to_the_screen_once() {
        let repo = tmp("repo-output");
        let game = tmp("game-output");
        let p = paths_with(&repo, &game);
        ensure_play_paths_on(&game, &p, || Some((800, 1280))).unwrap();
        assert_eq!(load(&game_ini(&game)).unwrap().get("fefw", "output").as_deref(), Some("720p"));
        // the ini exists now: a later choice stays and the screen is not asked again
        apply(&game, &[Edit { file: "game".into(), section: "fefw".into(), key: "output".into(), value: "console".into() }]).unwrap();
        ensure_play_paths_on(&game, &p, || panic!("asked again")).unwrap();
        assert_eq!(load(&game_ini(&game)).unwrap().get("fefw", "output").as_deref(), Some("console"));
        // an unknown screen keeps the console's size
        let game2 = tmp("game-output-unknown");
        ensure_play_paths_on(&game2, &paths_with(&repo, &game2), || None).unwrap();
        assert_eq!(load(&game_ini(&game2)).unwrap().get("fefw", "output").as_deref(), Some("console"));
    }

    #[test]
    fn install_locales_copies_the_shipped_tables_only_once() {
        let repo = tmp("repo");
        let game = tmp("game");
        fs::create_dir_all(repo.join("locales")).unwrap();
        fs::write(repo.join("locales").join("zh.ini"), "shipped zh").unwrap();
        fs::write(repo.join("locales").join("README.md"), "docs").unwrap();
        let p = paths_with(&repo, &game);

        install_locales(&game, &p);
        assert_eq!(fs::read_to_string(game.join("locales").join("zh.ini")).unwrap(), "shipped zh");
        assert!(!game.join("locales").join("README.md").exists(), "only the tables are copied");

        // the player's own copy is never replaced by a later run
        fs::write(game.join("locales").join("zh.ini"), "the player's own").unwrap();
        install_locales(&game, &p);
        assert_eq!(fs::read_to_string(game.join("locales").join("zh.ini")).unwrap(), "the player's own");
    }
}
