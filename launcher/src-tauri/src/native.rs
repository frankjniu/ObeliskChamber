// SPDX-License-Identifier: GPL-3.0-or-later
//! The native Linux tar is portable. Its config and build belong to this
//! install, even if the player already has the Proton launcher configured.

use crate::{exe_dir, setup::Paths, NATIVE};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const CONFIG: &str = "launcher-linux.json";
pub const TRINITY: &str = "Trinity Core needs a Windows DLL. Use the Proton package for this mod.";
pub const UPDATES: &str = "Unpack the new native Linux beta beside this one. Keep this folder until you have tested the new build.";
pub const SAVE_BUSY: &str = "Another copy is using these saves. Close it before starting the game or changing saves.";

pub fn data_dir() -> PathBuf {
    std::env::var_os("RECOMPLAUNCHER_DATA").map(PathBuf::from).filter(|d| d.is_absolute()).unwrap_or_else(exe_dir)
}

// Steam, another launcher or the player may have started the ELF directly.
// Compare the executable itself, not argv (the launcher also names the game).
#[cfg(target_os = "linux")]
pub fn running_in(dir: &Path) -> bool {
    use std::os::unix::fs::MetadataExt;
    let Ok(game) = fs::metadata(dir.join(crate::GAME)) else { return false };
    let Ok(processes) = fs::read_dir("/proc") else { return false };
    processes.flatten().any(|p| {
        p.file_name().to_string_lossy().bytes().all(|b| b.is_ascii_digit())
            && fs::metadata(p.path().join("exe")).is_ok_and(|exe| exe.dev() == game.dev() && exe.ino() == game.ino())
    })
}

// /proc/meminfo reports KiB. Keep one worker on small machines and
// prefer currently available memory over the installed amount.
pub fn auto_jobs(cpu_limit: usize, meminfo: &str) -> usize {
    let kib = |key| meminfo.lines().find_map(|line| {
        line.strip_prefix(key)?.split_whitespace().next()?.parse::<usize>().ok()
    });
    let available = kib("MemAvailable:").or_else(|| kib("MemTotal:")).unwrap_or(0);
    cpu_limit.min(available / (2 * 1024 * 1024)).max(1)
}

pub fn steam_target(p: &Paths) -> PathBuf {
    if NATIVE { exe_dir().join("ObeliskChamber-launcher.AppImage") } else { p.exe() }
}

pub fn build_env(cmd: &mut Command) {
    if NATIVE {
        cmd.env("FEFW_TARGET", "linux").env_remove("FEFW_ZIG");
    }
}

// Saves and Mods can open before a dump has been chosen. Check both the
// install and writable folder without requiring a dump or scanning mods.
pub fn check_install(game_dir: &Path, package: Option<&Path>) -> Result<(), String> {
    if !NATIVE {
        return Ok(());
    }
    let tools = package.ok_or("Run the launcher from the native Linux package.")?;
    let sdk = tools.join("build/sdk");
    if !sdk.join("libfefw_rt.a").is_file() || !sdk.join("libfefw_rt.syslibs").is_file()
        || [game_dir, tools.parent().unwrap_or(game_dir)].iter().any(|root| {
            ["ObeliskChamber.exe", "ObeliskChamber-launcher.exe", "fefw_rt.dll", "tools/build/sdk/fefw_rt.lib"]
                .iter().any(|file| root.join(file).exists())
        })
    {
        return Err("The native Linux tools are missing or mixed with a Windows build. Unpack the native Linux tar into an empty folder.".into());
    }
    Ok(())
}

pub fn preflight(p: &Paths) -> Result<(), String> {
    if !NATIVE {
        return Ok(());
    }
    check_install(&p.game_dir, p.package.as_deref())?;
    if std::env::var_os("NXRT_FS_MODS").is_some_and(|s| !s.is_empty()) {
        return Err("Remove NXRT_FS_MODS so the Linux build and the game use the same mods folder.".into());
    }
    check_mods(&p.mods())
}

// A DLL can be required by data or patches in the same mod. Refuse the
// entire set even if only one of its switches is enabled. Don't silently
// skip unreadable subtrees or follow links through a directory cycle.
fn check_mods(root: &Path) -> Result<(), String> {
    let problem = |e| format!("Cannot check mods in {}: {e}", root.display());
    if !root.try_exists().map_err(problem)? {
        return Ok(());
    }
    let mut pending = vec![root.to_owned()];
    let mut seen = std::collections::HashSet::new();
    while let Some(dir) = pending.pop() {
        if !seen.insert(dir.canonicalize().map_err(problem)?) {
            continue;
        }
        for entry in fs::read_dir(dir).map_err(problem)? {
            let path = entry.map_err(problem)?.path();
            if fs::metadata(&path).map_err(problem)?.is_dir() {
                pending.push(path);
            } else if path.extension().is_some_and(|s| s.eq_ignore_ascii_case("dll")) {
                return Err(format!("{} is a Windows DLL. Move the whole mod out of {} or play it with the Proton package. Its other files may need this DLL.",
                                   path.display(), root.display()));
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    #[cfg(all(target_os = "linux", feature = "native-linux"))]
    fn opening_saves_or_mods_cannot_mark_a_windows_folder() {
        let root = std::env::temp_dir().join(format!("oc-windows-save-{}", std::process::id()));
        fs::create_dir_all(root.join("save")).unwrap();
        fs::write(root.join("ObeliskChamber.exe"), b"fixture").unwrap();
        assert!(crate::flipped(root.clone()).is_err());
        assert_eq!(fs::read_dir(&root).unwrap().count(), 2);
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    #[cfg(all(target_os = "linux", feature = "native-linux"))]
    fn detects_a_direct_game_start_in_this_install_only() {
        let dir = std::env::temp_dir().join(format!("oc-running-{}", std::process::id()));
        fs::create_dir_all(dir.join("other")).unwrap();
        let game = dir.join(crate::GAME);
        fs::copy("/bin/sleep", &game).unwrap();
        fs::copy("/bin/sleep", dir.join("other").join(crate::GAME)).unwrap();
        let mut child = Command::new(&game).arg("10").spawn().unwrap();
        let found = running_in(&dir);
        let unrelated = running_in(&dir.join("other"));
        child.kill().unwrap();
        child.wait().unwrap();
        assert!(found && !unrelated && !running_in(&dir));
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn automatic_jobs_fit_memory_and_cpu_limits() {
        let memory = "MemTotal: 33554432 kB\nMemAvailable: 16777216 kB\n";
        assert_eq!(auto_jobs(15, memory), 8);
        assert_eq!(auto_jobs(3, memory), 3);
        assert_eq!(auto_jobs(15, "MemTotal: 8388608 kB"), 4);
        assert_eq!(auto_jobs(15, "MemAvailable: 512000 kB"), 1);
        assert_eq!(auto_jobs(15, ""), 1);
        assert_eq!(crate::jobs_of(&crate::Config { jobs: 19, ..Default::default() }), 19);
    }

    #[test]
    fn refuse_a_mixed_mod_without_removing_its_data() {
        let root = std::env::temp_dir().join(format!("oc-linux-mod-{}", std::process::id()));
        let files = root.join("Mixed/romfs");
        fs::create_dir_all(&files).unwrap();
        fs::write(files.join("table"), "data").unwrap();
        assert!(check_mods(&root).is_ok());
        fs::write(root.join("Mixed/Core.DlL"), "code").unwrap();
        let error = check_mods(&root).unwrap_err();
        assert!(error.contains("Mixed") && error.contains("Core.DlL") && error.contains("Proton"));
        assert_eq!(fs::read(files.join("table")).unwrap(), b"data");
        fs::remove_dir_all(root).unwrap();
    }

    #[cfg(all(target_os = "linux", feature = "native-linux"))]
    #[test]
    fn build_and_run_linux_even_with_a_wine_setting() {
        let dir = Path::new("/tmp/Native game");
        let exe = dir.join(crate::GAME);
        let runner = crate::play::runner("wine").unwrap();
        let (cmd, _) = crate::play::game_command(&exe, dir, dir, &runner);
        assert_eq!(cmd.get_program(), dir.join("ObeliskChamber"));
        assert_eq!(cmd.get_current_dir(), Some(dir));
        assert!(!cmd.get_envs().any(|(k, _)| k == "STEAM_COMPAT_MOUNTS"));
        let mut build = Command::new("python3");
        build_env(&mut build);
        assert!(build.get_envs().any(|(k, v)| k == "FEFW_TARGET" && v.unwrap() == "linux"));
    }
}
