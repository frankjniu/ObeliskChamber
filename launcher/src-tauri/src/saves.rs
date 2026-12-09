//! Save backups: copies of the game's save folder in `save-backups/` of the run folder, made by the launcher before Play when
//! something changed (the first Play, a new launcher version, Set up built the game again) and at most once a day otherwise, plus
//! the player's own "Back up now". The newest AUTO_KEEP automatic ones are kept; the player's own and the safety copies made before
//! a restore or an import are never removed by the launcher.
//! Restore puts a backup back; Import puts in the saves of another install (fefw-recomp, EmblemWeave, an older ObeliskChamber): both
//! first make a safety copy of the current saves, and replace the save folder as a whole (never a merge, which could mix the files of
//! two playthroughs). Nothing here runs while the game runs (main.rs), and nothing is ever written into the source of an import.
//!
//! The save folder is the game's `[fs] save_dir` (runtime/src/services/common.cpp save_dir): a path relative to the run folder (the
//! launcher writes `save`), an absolute one (`Z:/x` is /x on Linux), or, when empty, `%APPDATA%\FortunesWeaveRecompPC\save` on Windows.
//! Inside it, account saves are `account/<user id>/` with `account/<user id>.meta` beside it (runtime/src/services/fs.cpp).

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

pub const DIR: &str = "save-backups";
/// Automatic backups kept (the newest ones).
pub const AUTO_KEEP: usize = 5;
/// A save folder larger than this is not copied (a wrong [fs] save_dir pointing at a whole drive, for one).
const MAX_BYTES: u64 = 2 * 1024 * 1024 * 1024;
const MAX_FILES: u64 = 100_000;
/// An automatic backup at most this often when nothing else changed.
const DAILY: u64 = 24 * 3600;
const META: &str = "backup.json";
/// The account save folder of the game's own user (runtime ObeliskChamber_core.cpp: uid 0x1 / "FEFWRcmp", as fs.cpp names it),
/// the same in fefw-recomp and EmblemWeave, whose runtime this one comes from.
pub const DEFAULT_USER: &str = "0100000000000000706d635257464546";

/// Reasons a backup is made. The first four are automatic (pruned to AUTO_KEEP).
const AUTO_REASONS: [&str; 4] = ["first", "update", "setup", "daily"];

#[derive(Serialize, Deserialize, Clone, Default, Debug, PartialEq)]
#[serde(default)]
pub struct Backup {
    /// The folder's name in save-backups/.
    pub name: String,
    /// Seconds since 1970.
    pub made_at: u64,
    /// first, update, setup, daily (automatic); manual; before-restore, before-import
    pub reason: String,
    /// The launcher version that made it.
    pub version: String,
    pub files: u64,
    pub bytes: u64,
}

#[derive(Serialize, Default)]
pub struct Info {
    /// The save folder, None when it cannot be known (an empty [fs] save_dir on Linux: it is inside the Wine prefix).
    pub root: Option<String>,
    pub root_exists: bool,
    pub backups_dir: String,
    /// Newest first.
    pub backups: Vec<Backup>,
    /// Windows: saves in the game's default folder (%APPDATA%\FortunesWeaveRecompPC\save) while the save folder is another one, as
    /// left by a build that kept them there: Import brings them over.
    pub elsewhere: Option<String>,
    /// Why the last automatic backup before Play failed, until a backup works again (the Play page shows it: the launcher has no
    /// console to print it to).
    pub auto_error: Option<String>,
}

static AUTO_ERROR: std::sync::Mutex<Option<String>> = std::sync::Mutex::new(None);

/// A restore or an import is replacing the save folder: Play waits (main.rs play), and a second one is refused.
static REPLACING: AtomicBool = AtomicBool::new(false);
pub fn replacing() -> bool {
    REPLACING.load(Ordering::SeqCst)
}
struct Replacing;
impl Replacing {
    fn take() -> Result<Replacing, String> {
        REPLACING.compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst).map(|_| Replacing).map_err(|_| "The saves are already being replaced: wait for that first.".to_string())
    }
}
impl Drop for Replacing {
    fn drop(&mut self) {
        REPLACING.store(false, Ordering::SeqCst);
    }
}

/// Whether any ObeliskChamber.exe runs on this PC (started by another launcher window, Steam or by hand: this launcher's own status
/// does not see those). When it cannot be told, false.
pub fn game_running_anywhere() -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        let out = std::process::Command::new("tasklist.exe")
            .args(["/NH", "/FO", "CSV", "/FI", "IMAGENAME eq ObeliskChamber.exe"])
            .creation_flags(0x0800_0000) // CREATE_NO_WINDOW
            .output();
        return out.map(|o| String::from_utf8_lossy(&o.stdout).to_ascii_lowercase().contains("\"obeliskchamber.exe\"")).unwrap_or(false);
    }
    #[cfg(not(windows))]
    {
        std::process::Command::new("pgrep").args(["-f", "ObeliskChamber.exe"]).output().map(|o| o.status.success()).unwrap_or(false)
    }
}

/// Neither folder may hold the other: a restore would move the backups away with the saves.
fn apart(root: &Path, game_dir: &Path) -> Result<(), String> {
    let b = backups_dir(game_dir);
    let canon = |p: &Path| fs::canonicalize(p).unwrap_or_else(|_| p.to_path_buf());
    let (r, b) = (canon(root), canon(&b));
    if r.starts_with(&b) || b.starts_with(&r) {
        return Err(format!("The save folder ({}) and the backups ({}) overlap: set Save folder in Settings to a folder of its own.", root.display(), b.display()));
    }
    Ok(())
}

fn now() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

/// The game's save folder for this run folder.
pub fn save_root(game_dir: &Path) -> Option<PathBuf> {
    let v = crate::mods::game_setting(game_dir, "fs", "save_dir").unwrap_or_default().replace('\\', "/");
    let v = v.trim();
    if v.is_empty() {
        if cfg!(windows) {
            let appdata = std::env::var_os("APPDATA")?;
            return Some(PathBuf::from(appdata).join("FortunesWeaveRecompPC").join("save"));
        }
        return None;
    }
    if !cfg!(windows) {
        if let Some(rest) = v.strip_prefix("Z:").or_else(|| v.strip_prefix("z:")) {
            return Some(PathBuf::from(rest));
        }
        // another drive of the Wine prefix (C:/users/...): not a path here
        if v.len() >= 2 && v.as_bytes()[1] == b':' && v.as_bytes()[0].is_ascii_alphabetic() {
            return None;
        }
    }
    let p = PathBuf::from(v);
    Some(if p.is_absolute() { p } else { game_dir.join(p) })
}

pub fn backups_dir(game_dir: &Path) -> PathBuf {
    game_dir.join(DIR)
}

/// Files and bytes under `dir` (links not followed), stopping past the limits.
fn measure(dir: &Path) -> (u64, u64) {
    let (mut files, mut bytes) = (0u64, 0u64);
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_dir() {
                stack.push(e.path());
            } else if ft.is_file() {
                files += 1;
                bytes += e.metadata().map(|m| m.len()).unwrap_or(0);
                if files > MAX_FILES || bytes > MAX_BYTES {
                    return (files, bytes);
                }
            }
        }
    }
    (files, bytes)
}

/// Copies the folder `from` to `to` (which must not exist). Links are not copied.
fn copy_tree(from: &Path, to: &Path) -> Result<(), String> {
    fs::create_dir_all(to).map_err(|e| format!("Could not create {}: {e}", to.display()))?;
    for e in fs::read_dir(from).map_err(|e| format!("Could not read {}: {e}", from.display()))?.flatten() {
        let ft = e.file_type().map_err(|e| e.to_string())?;
        let dst = to.join(e.file_name());
        if ft.is_dir() {
            copy_tree(&e.path(), &dst)?;
        } else if ft.is_file() {
            fs::copy(e.path(), &dst).map_err(|err| format!("Could not copy {}: {err}", e.path().display()))?;
        }
    }
    Ok(())
}

/// "2026-12-05_18-40-20" (UTC) for seconds since 1970.
fn stamp(secs: u64) -> String {
    let days = (secs / 86400) as i64;
    let rem = secs % 86400;
    // civil from days (Howard Hinnant's algorithm)
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z.rem_euclid(146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    format!("{y:04}-{m:02}-{d:02}_{:02}-{:02}-{:02}", rem / 3600, rem % 3600 / 60, rem % 60)
}

/// The backups in save-backups/, newest first. Folders without a readable backup.json are not the launcher's and are left out.
pub fn list(game_dir: &Path) -> Vec<Backup> {
    let mut v: Vec<Backup> = fs::read_dir(backups_dir(game_dir))
        .map(|rd| {
            rd.flatten()
                .filter(|e| e.path().is_dir())
                .filter_map(|e| {
                    let b: Backup = serde_json::from_slice(&fs::read(e.path().join(META)).ok()?).ok()?;
                    Some(Backup { name: e.file_name().to_string_lossy().into_owned(), ..b })
                })
                .collect()
        })
        .unwrap_or_default();
    v.sort_by(|a, b| b.made_at.cmp(&a.made_at).then_with(|| b.name.cmp(&a.name)));
    v
}

pub fn info(game_dir: &Path) -> Info {
    let root = save_root(game_dir);
    let elsewhere = std::env::var_os("APPDATA")
        .filter(|_| cfg!(windows))
        .map(|a| PathBuf::from(a).join("FortunesWeaveRecompPC").join("save"))
        .filter(|d| !users(d).is_empty())
        .filter(|d| root.as_ref().is_some_and(|r| fs::canonicalize(r).ok() != fs::canonicalize(d).ok()))
        .map(|d| d.to_string_lossy().into_owned());
    Info {
        elsewhere,
        root_exists: root.as_ref().is_some_and(|r| r.is_dir()),
        root: root.map(|r| r.to_string_lossy().into_owned()),
        backups_dir: backups_dir(game_dir).to_string_lossy().into_owned(),
        backups: list(game_dir),
        auto_error: AUTO_ERROR.lock().unwrap().clone(),
    }
}

/// Copies the save folder into a new backup. Err when there is nothing to back up or it cannot be copied.
pub fn backup(game_dir: &Path, reason: &str, version: &str) -> Result<Backup, String> {
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    if !root.is_dir() {
        return Err(format!("There are no saves yet ({} does not exist).", root.display()));
    }
    apart(&root, game_dir)?;
    let (files, bytes) = measure(&root);
    if files == 0 {
        return Err("There are no saves yet: the save folder is empty.".into());
    }
    if files > MAX_FILES || bytes > MAX_BYTES {
        return Err(format!("The save folder {} is too large to back up (over 2 GB or 100,000 files): check Save folder in Settings.", root.display()));
    }
    let made_at = now();
    let dir = backups_dir(game_dir);
    fs::create_dir_all(&dir).map_err(|e| format!("Could not create {}: {e}", dir.display()))?;
    let base = format!("{}_{reason}", stamp(made_at));
    let mut name = base.clone();
    let mut n = 2;
    while dir.join(&name).exists() || dir.join(format!(".{name}.tmp")).exists() {
        name = format!("{base}-{n}");
        n += 1;
    }
    // copied under a hidden name first, so a backup cut short (the PC turned off) never looks complete
    let tmp = dir.join(format!(".{name}.tmp"));
    let b = Backup { name: name.clone(), made_at, reason: reason.into(), version: version.into(), files, bytes };
    let r = copy_tree(&root, &tmp.join("save"))
        .and_then(|_| fs::write(tmp.join(META), serde_json::to_vec_pretty(&b).unwrap_or_default()).map_err(|e| e.to_string()))
        .and_then(|_| fs::rename(&tmp, dir.join(&name)).map_err(|e| e.to_string()));
    if let Err(e) = r {
        let _ = fs::remove_dir_all(&tmp);
        return Err(format!("Could not back up the saves: {e}"));
    }
    *AUTO_ERROR.lock().unwrap() = None; // backups work again
    Ok(b)
}

/// Removes the oldest automatic backups past AUTO_KEEP, and copies left from a backup that was cut short.
fn prune(game_dir: &Path) {
    let dir = backups_dir(game_dir);
    for e in fs::read_dir(&dir).into_iter().flatten().flatten() {
        let n = e.file_name().to_string_lossy().into_owned();
        // left by a backup cut short; one younger than an hour may still be running (another launcher window)
        let old = e.metadata().and_then(|m| m.modified()).ok().and_then(|m| m.elapsed().ok()).is_some_and(|a| a.as_secs() > 3600);
        if n.starts_with('.') && n.ends_with(".tmp") && old {
            let _ = fs::remove_dir_all(e.path());
        }
    }
    let auto: Vec<Backup> = list(game_dir).into_iter().filter(|b| AUTO_REASONS.contains(&b.reason.as_str())).collect();
    for b in auto.iter().skip(AUTO_KEEP) {
        let _ = fs::remove_dir_all(dir.join(&b.name));
    }
}

/// Why an automatic backup is due before Play, or None.
pub fn due(game_dir: &Path, exe: &Path, version: &str) -> Option<&'static str> {
    let last = list(game_dir).into_iter().find(|b| AUTO_REASONS.contains(&b.reason.as_str()))?;
    let built = fs::metadata(exe).and_then(|m| m.modified()).ok().and_then(|m| m.duration_since(UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs());
    if last.version != version {
        Some("update")
    } else if built > last.made_at && built <= now() + 60 {
        // (an exe dated in the future, by a clock that was off, would make a backup at every Play and push the good ones out)
        Some("setup")
    } else if now().saturating_sub(last.made_at) >= DAILY {
        Some("daily")
    } else {
        None
    }
}

/// The automatic backup before Play: made when due (or when there is none yet and there are saves), then old ones pruned.
/// Ok(None): none was due. Never stops Play: the caller only logs an Err.
pub fn auto_backup(game_dir: &Path, exe: &Path, version: &str) -> Result<Option<Backup>, String> {
    let has_auto = list(game_dir).iter().any(|b| AUTO_REASONS.contains(&b.reason.as_str()));
    let reason = if has_auto { due(game_dir, exe, version) } else { Some("first") };
    let Some(reason) = reason else { return Ok(None) };
    let root = save_root(game_dir);
    if !root.as_ref().is_some_and(|r| r.is_dir() && fs::read_dir(r).map(|mut d| d.next().is_some()).unwrap_or(false)) {
        return Ok(None); // no saves yet
    }
    let b = backup(game_dir, reason, version).inspect_err(|e| *AUTO_ERROR.lock().unwrap() = Some(e.clone()))?;
    prune(game_dir);
    Ok(Some(b))
}

/// Replaces the save folder with a copy of `from` (a folder holding account/ ...). The old one is moved aside first and put back if
/// the copy fails.
fn replace_root(root: &Path, from: &Path) -> Result<(), String> {
    let parent = root.parent().ok_or("The save folder has no parent folder.")?;
    fs::create_dir_all(parent).map_err(|e| format!("Could not create {}: {e}", parent.display()))?;
    let leaf = root.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_else(|| "save".into());
    let new = parent.join(format!(".{leaf}.oc-new"));
    // the current saves are moved aside under a name of their own: one left by an earlier replace that failed may still be the only
    // copy of something, so it is never reused or deleted here
    let mut old = parent.join(format!(".{leaf}.oc-old-{}", now()));
    let mut n = 2;
    while old.exists() {
        old = parent.join(format!(".{leaf}.oc-old-{}-{n}", now()));
        n += 1;
    }
    let _ = fs::remove_dir_all(&new);
    if let Err(e) = copy_tree(from, &new) {
        let _ = fs::remove_dir_all(&new);
        return Err(e);
    }
    let had = root.exists();
    if had {
        fs::rename(root, &old).map_err(|e| {
            let _ = fs::remove_dir_all(&new);
            format!("Could not move the current saves aside (is a file in it open?): {e}")
        })?;
    }
    if let Err(e) = fs::rename(&new, root) {
        let _ = fs::remove_dir_all(&new);
        if had && fs::rename(&old, root).is_err() {
            return Err(format!("Could not put the saves in place ({e}), nor the old ones back: they are in {}. Move that folder back to {} by hand.", old.display(), root.display()));
        }
        return Err(format!("Could not put the saves in place: {e}"));
    }
    if had {
        let _ = fs::remove_dir_all(&old);
    }
    Ok(())
}

/// A safety copy of the current saves before they are replaced; nothing to copy is fine (no saves yet).
fn safety(game_dir: &Path, reason: &str, version: &str) -> Result<Option<Backup>, String> {
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    if !root.is_dir() || measure(&root).0 == 0 {
        return Ok(None);
    }
    backup(game_dir, reason, version).map(Some)
}

/// Puts the backup `name` back as the save folder, after a safety copy of the current saves. Returns that copy.
fn may_replace() -> Result<Replacing, String> {
    let g = Replacing::take()?;
    if game_running_anywhere() {
        return Err("ObeliskChamber.exe is running: close the game first, then change the saves.".into());
    }
    Ok(g)
}

pub fn restore(game_dir: &Path, name: &str, version: &str) -> Result<Option<Backup>, String> {
    if name.is_empty() || name.starts_with('.') || name.contains(['/', '\\', ':']) {
        return Err("No such backup.".into());
    }
    let _g = may_replace()?;
    let src = backups_dir(game_dir).join(name).join("save");
    if !src.join("account").is_dir() && measure(&src).0 == 0 {
        return Err("That backup holds no saves.".into());
    }
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    apart(&root, game_dir)?;
    let kept = safety(game_dir, "before-restore", version)?;
    replace_root(&root, &src)?;
    Ok(kept)
}

/// The save folder inside what the player picked for Import: the folder itself when it holds account/, its save/ (a game folder),
/// or the parent of a picked account/ folder.
pub fn find_import_root(picked: &Path) -> Option<PathBuf> {
    if picked.join("account").is_dir() {
        return Some(picked.to_path_buf());
    }
    if picked.join("save").join("account").is_dir() {
        return Some(picked.join("save"));
    }
    if picked.file_name().is_some_and(|n| n.eq_ignore_ascii_case("account")) {
        return picked.parent().map(Path::to_path_buf);
    }
    None
}

/// The user folders below account/ (folders whose name is 32 hex digits).
fn users(root: &Path) -> Vec<String> {
    let mut v: Vec<String> = fs::read_dir(root.join("account"))
        .into_iter()
        .flatten()
        .flatten()
        .filter(|e| e.path().is_dir())
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.len() == 32 && n.bytes().all(|b| b.is_ascii_hexdigit()))
        .collect();
    v.sort();
    v
}

/// Imports the saves of another install as this one's save folder, after a safety copy of the current saves. The import's account
/// save must be the game's own user (DEFAULT_USER, or the one this save folder already has): saves of another user id would not be
/// found by the game, so they are refused with the reason rather than copied in.
pub fn import(game_dir: &Path, picked: &Path, version: &str) -> Result<Option<Backup>, String> {
    let src = find_import_root(picked).ok_or(
        "No saves found there. Pick the save folder of the other install (the folder that holds account), or that install's folder if its saves are in save inside it.",
    )?;
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    apart(&root, game_dir)?;
    let _g = may_replace()?;
    let same = |a: &Path, b: &Path| match (fs::canonicalize(a), fs::canonicalize(b)) {
        (Ok(x), Ok(y)) => x == y,
        _ => false,
    };
    if same(&src, &root) || src.starts_with(&root) || same(&src, &backups_dir(game_dir)) {
        return Err("That is this install's own save folder.".into());
    }
    let theirs = users(&src);
    if theirs.is_empty() {
        return Err("No account saves found in that folder (account has no user folder).".into());
    }
    let ours = users(&root);
    let expected = if ours.len() == 1 { ours[0].clone() } else { DEFAULT_USER.to_string() };
    let custom_uid = crate::mods::game_setting(game_dir, "account", "uid").is_some_and(|v| !v.trim().is_empty());
    if !custom_uid && !theirs.iter().any(|u| u.eq_ignore_ascii_case(&expected)) {
        return Err(format!(
            "Those saves belong to another user id ({}), which this game does not use ({expected}), so it would not find them.",
            theirs.join(", ")
        ));
    }
    let (files, bytes) = measure(&src);
    if files > MAX_FILES || bytes > MAX_BYTES {
        return Err("That folder is too large to be a save folder (over 2 GB or 100,000 files).".into());
    }
    let kept = safety(game_dir, "before-import", version)?;
    replace_root(&root, &src)?;
    Ok(kept)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tmp(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc-saves-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn put(p: &Path, text: &str) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, text).unwrap();
    }

    /// restore and import share one process-wide guard (REPLACING): tests that run them must not overlap, or one is refused
    fn one_replace_at_a_time() -> std::sync::MutexGuard<'static, ()> {
        static ONE: std::sync::Mutex<()> = std::sync::Mutex::new(());
        ONE.lock().unwrap_or_else(|e| e.into_inner())
    }

    #[test]
    fn stamps_are_utc_dates() {
        assert_eq!(stamp(0), "1970-01-01_00-00-00");
        assert_eq!(stamp(1_796_582_420), "2026-12-06_18-40-20");
        assert_eq!(stamp(951_782_400), "2000-02-29_00-00-00");
    }

    #[test]
    fn save_root_follows_the_ini() {
        let g = tmp("root");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        assert_eq!(save_root(&g), Some(g.join("save")));
        let abs = g.join("elsewhere");
        put(&g.join("ObeliskChamber.ini"), &format!("[fs]\nsave_dir = {}\n", abs.display()));
        assert_eq!(save_root(&g), Some(abs));
        if !cfg!(windows) {
            put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = Z:/home/me/s\n");
            assert_eq!(save_root(&g), Some(PathBuf::from("/home/me/s")));
            put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir =\n");
            assert_eq!(save_root(&g), None);
        }
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn automatic_backups_are_made_when_due_and_pruned() {
        let g = tmp("auto");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        let exe = g.join("ObeliskChamber.exe");
        put(&exe, "MZ");
        // no saves yet: nothing
        assert_eq!(auto_backup(&g, &exe, "0.3.6").unwrap(), None);
        put(&g.join("save/account").join(DEFAULT_USER).join("000/Auto"), "a");
        let b = auto_backup(&g, &exe, "0.3.6").unwrap().unwrap();
        assert_eq!((b.reason.as_str(), b.files), ("first", 1));
        assert_eq!(fs::read_to_string(backups_dir(&g).join(&b.name).join("save/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "a");
        // nothing changed: none due
        assert_eq!(auto_backup(&g, &exe, "0.3.6").unwrap(), None);
        // a new launcher version
        assert_eq!(auto_backup(&g, &exe, "0.3.7").unwrap().unwrap().reason, "update");
        // pruned to AUTO_KEEP; the player's own stay
        let manual = backup(&g, "manual", "0.3.7").unwrap();
        for i in 0..AUTO_KEEP + 2 {
            auto_backup(&g, &exe, &format!("1.0.{i}")).unwrap().unwrap();
        }
        let all = list(&g);
        assert_eq!(all.iter().filter(|b| AUTO_REASONS.contains(&b.reason.as_str())).count(), AUTO_KEEP);
        assert!(all.iter().any(|b| b.name == manual.name));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn restore_keeps_a_safety_copy_and_replaces_the_whole_folder() {
        let _one = one_replace_at_a_time();
        let g = tmp("restore");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        let user = g.join("save/account").join(DEFAULT_USER);
        put(&user.join("000/Auto"), "old");
        let b = backup(&g, "manual", "v").unwrap();
        put(&user.join("000/Auto"), "new");
        put(&user.join("001/Auto"), "later slot");
        let kept = restore(&g, &b.name, "v").unwrap().unwrap();
        assert_eq!(kept.reason, "before-restore");
        assert_eq!(fs::read_to_string(user.join("000/Auto")).unwrap(), "old");
        assert!(!user.join("001").exists(), "a restore is not a merge");
        assert_eq!(fs::read_to_string(backups_dir(&g).join(&kept.name).join("save/account").join(DEFAULT_USER).join("001/Auto")).unwrap(), "later slot");
        assert!(restore(&g, "../x", "v").is_err());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn import_finds_the_save_folder_and_checks_the_user() {
        let _one = one_replace_at_a_time();
        let g = tmp("import");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        let other = tmp("import-src");
        put(&other.join("save/account").join(DEFAULT_USER).join("000/Auto"), "theirs");
        put(&other.join(format!("save/account/{DEFAULT_USER}.meta")), "size=1\n");
        assert_eq!(find_import_root(&other), Some(other.join("save")));
        assert_eq!(find_import_root(&other.join("save/account")), Some(other.join("save")));
        assert_eq!(find_import_root(&g), None);
        // no saves here yet: nothing to keep
        assert_eq!(import(&g, &other, "v").unwrap(), None);
        assert_eq!(fs::read_to_string(g.join("save/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "theirs");
        assert!(g.join(format!("save/account/{DEFAULT_USER}.meta")).is_file());
        assert!(other.join("save/account").join(DEFAULT_USER).join("000/Auto").is_file(), "the source is untouched");
        // another user id is refused
        let stranger = tmp("import-stranger");
        put(&stranger.join("account/0123456789abcdef0123456789abcdef/000/Auto"), "x");
        assert!(import(&g, &stranger, "v").unwrap_err().contains("another user id"));
        // its own save folder is refused
        assert!(import(&g, &g.join("save"), "v").is_err());
        for d in [&g, &other, &stranger] {
            let _ = fs::remove_dir_all(d);
        }
    }
}
