// SPDX-License-Identifier: GPL-3.0-or-later
//! Reads a `.nup` package (https://github.com/a55uka/nup, format 1) and unpacks it into the folder layout the rest
//! of the launcher expects: `<out>/base/{exefs,romfs}`, `<out>/updates/<version>/{exefs,romfs}` and, for the add-on content (DLC)
//! in the package, `<out>/dlc/<title id>/romfs`. Only the exefs and romfs subtrees of each package are written.

use std::fs::{self, File};
use std::io::{BufReader, BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

const NO_DIR: u32 = 0xFFFF_FFFF;
const KIND_BASE: u8 = 0;
const KIND_UPDATE: u8 = 1;
const KIND_ADDON: u8 = 2;
const MARKER: &str = ".nup_done";

struct Package {
    title_id: u64,
    root_dir: u32,
    exefs_dir: u32,
    romfs_dir: u32,
    version: u32,
    kind: u8,
}

struct Dir {
    name: String,
    first_child: u32,
    child_count: u32,
}

struct FileNode {
    name: String,
    size: u64,
    extent_offset: u64,
    extent_size: u64,
    codec: u8,
}

struct Nup {
    uuid: [u8; 16],
    file_size: u64,
    packages: Vec<Package>,
    dirs: Vec<Dir>,
    files: Vec<FileNode>,
    children: Vec<u32>,
}

fn u32_at(b: &[u8], o: usize) -> Result<u32, String> {
    b.get(o..o + 4).map(|s| u32::from_le_bytes(s.try_into().unwrap())).ok_or_else(|| "The .nup file is truncated.".to_string())
}
fn u64_at(b: &[u8], o: usize) -> Result<u64, String> {
    b.get(o..o + 8).map(|s| u64::from_le_bytes(s.try_into().unwrap())).ok_or_else(|| "The .nup file is truncated.".to_string())
}

fn parse(f: &mut File) -> Result<Nup, String> {
    let real_size = f.metadata().map_err(|e| e.to_string())?.len();
    let mut sb = [0u8; 0x80];
    f.read_exact(&mut sb).map_err(|_| "This file is too small to be a .nup package.".to_string())?;
    if &sb[0..4] != b"NUP\x01" {
        return Err("This is not a .nup package (wrong header).".into());
    }
    let toc_offset = u64_at(&sb, 0x08)?;
    let toc_size = u64_at(&sb, 0x10)?;
    let file_size = u64_at(&sb, 0x40)?;
    if u32_at(&sb, 0x4C)? != 0 {
        return Err("This .nup uses features this launcher does not know.".into());
    }
    if file_size != real_size || toc_offset.checked_add(toc_size).map_or(true, |e| e > real_size) || toc_size > (1 << 30) {
        return Err("The .nup file is damaged or incomplete (size mismatch).".into());
    }
    let mut uuid = [0u8; 16];
    uuid.copy_from_slice(&sb[0x50..0x60]);

    let mut toc = vec![0u8; toc_size as usize];
    f.seek(SeekFrom::Start(toc_offset)).map_err(|e| e.to_string())?;
    f.read_exact(&mut toc).map_err(|e| e.to_string())?;
    if toc.get(0..4) != Some(b"TOC\x01") {
        return Err("The .nup table of contents is invalid.".into());
    }
    let pkg_count = u32_at(&toc, 4)? as usize;
    let dir_count = u64_at(&toc, 8)? as usize;
    let file_count = u64_at(&toc, 0x10)? as usize;
    let pool_off = u64_at(&toc, 0x18)? as usize;
    let pool_size = u64_at(&toc, 0x20)? as usize;
    let pool = toc.get(pool_off..pool_off.saturating_add(pool_size)).ok_or("The .nup string table is out of bounds.")?;

    let name_at = |off: u32, len: u32| -> Result<String, String> {
        let (o, l) = (off as usize, len as usize);
        let raw = pool.get(o..o.saturating_add(l)).ok_or("A name in the .nup is out of bounds.")?;
        Ok(String::from_utf8_lossy(raw).into_owned())
    };

    let mut pos = 0x30usize;
    let mut packages = Vec::with_capacity(pkg_count);
    for _ in 0..pkg_count {
        packages.push(Package {
            title_id: u64_at(&toc, pos)?,
            root_dir: u32_at(&toc, pos + 0x08)?,
            exefs_dir: u32_at(&toc, pos + 0x0C)?,
            romfs_dir: u32_at(&toc, pos + 0x10)?,
            version: u32_at(&toc, pos + 0x14)?,
            kind: *toc.get(pos + 0x18).ok_or("The .nup file is truncated.")?,
        });
        pos += 0x40;
    }
    let mut dirs = Vec::with_capacity(dir_count);
    for _ in 0..dir_count {
        dirs.push(Dir { name: name_at(u32_at(&toc, pos)?, u32_at(&toc, pos + 4)?)?, first_child: u32_at(&toc, pos + 8)?, child_count: u32_at(&toc, pos + 0xC)? });
        pos += 0x18;
    }
    let mut files = Vec::with_capacity(file_count);
    for _ in 0..file_count {
        files.push(FileNode {
            name: name_at(u32_at(&toc, pos)?, u32_at(&toc, pos + 4)?)?,
            size: u64_at(&toc, pos + 8)?,
            extent_offset: u64_at(&toc, pos + 0x10)?,
            extent_size: u64_at(&toc, pos + 0x18)?,
            codec: *toc.get(pos + 0x40).ok_or("The .nup file is truncated.")?,
        });
        pos += 0x50;
    }
    if pool_off < pos || (pool_off - pos) % 4 != 0 {
        return Err("The .nup table of contents is invalid.".into());
    }
    let children = (0..(pool_off - pos) / 4).map(|i| u32_at(&toc, pos + i * 4)).collect::<Result<Vec<_>, _>>()?;
    Ok(Nup { uuid, file_size, packages, dirs, files, children })
}

/// Names in a package are labels, never paths.
fn safe_name(n: &str) -> Result<&str, String> {
    if n.is_empty() || n == "." || n == ".." || n.contains(['/', '\\', ':', '\0']) {
        return Err(format!("The .nup contains an unsafe file name: {:?}", n));
    }
    Ok(n)
}

struct Extractor<'a> {
    nup: &'a Nup,
    src: BufReader<File>,
    done: u64,
    total: u64,
    progress: &'a mut dyn FnMut(u64, u64, &str),
    cancel: &'a dyn Fn() -> bool,
}

impl Extractor<'_> {
    fn dir_total(&self, d: u32, depth: u32) -> u64 {
        if depth > 64 {
            return 0;
        }
        let dir = &self.nup.dirs[d as usize];
        let dc = self.nup.dirs.len() as u32;
        (dir.first_child..dir.first_child.saturating_add(dir.child_count))
            .filter_map(|s| self.nup.children.get(s as usize).copied())
            .map(|id| if id < dc { self.dir_total(id, depth + 1) } else { self.nup.files.get((id - dc) as usize).map_or(0, |f| f.size) })
            .fold(0, u64::saturating_add)
    }

    fn dir(&mut self, d: u32, out: &Path, depth: u32, check: bool) -> Result<(), String> {
        if depth > 64 {
            return Err("The .nup folder tree is too deep.".into());
        }
        let nup = self.nup;
        let dir = nup.dirs.get(d as usize).ok_or("The .nup refers to a folder that does not exist.")?;
        if check {
            if !out.is_dir() { return Err(format!("Missing {}", out.display())); }
        } else {
            fs::create_dir_all(out).map_err(|e| format!("cannot create {}: {}", out.display(), e))?;
        }
        let dc = nup.dirs.len() as u32;
        for slot in dir.first_child..dir.first_child.saturating_add(dir.child_count) {
            let id = *nup.children.get(slot as usize).ok_or("The .nup folder listing is out of bounds.")?;
            if id < dc {
                let sub = &nup.dirs[id as usize];
                self.dir(id, &out.join(safe_name(&sub.name)?), depth + 1, check)?;
            } else {
                let f = nup.files.get((id - dc) as usize).ok_or("The .nup refers to a file that does not exist.")?;
                let path = out.join(safe_name(&f.name)?);
                if check {
                    if !path.metadata().is_ok_and(|m| m.is_file() && m.len() == f.size) {
                        return Err(format!("Missing or incomplete {}", path.display()));
                    }
                } else {
                    self.file(f, &path)?;
                }
            }
        }
        Ok(())
    }

    fn file(&mut self, f: &FileNode, dest: &Path) -> Result<(), String> {
        if (self.cancel)() {
            return Err("cancelled".into());
        }
        (self.progress)(self.done, self.total, &f.name);
        let mut out = BufWriter::with_capacity(1 << 20, File::create(dest).map_err(|e| format!("cannot write {}: {}", dest.display(), e))?);
        if f.size > 0 {
            if f.extent_offset.checked_add(f.extent_size).map_or(true, |e| e > self.nup.file_size) {
                return Err(format!("{} points outside the .nup file.", f.name));
            }
            self.src.seek(SeekFrom::Start(f.extent_offset)).map_err(|e| e.to_string())?;
            let mut part = (&mut self.src).take(f.extent_size);
            let written = match f.codec {
                0 => std::io::copy(&mut part, &mut out).map_err(|e| e.to_string())?,
                1 => {
                    let mut dec = zstd::stream::read::Decoder::new(&mut part).map_err(|e| e.to_string())?;
                    std::io::copy(&mut dec, &mut out).map_err(|e| format!("{} could not be decompressed: {}", f.name, e))?
                }
                c => return Err(format!("{} uses an unknown compression ({}).", f.name, c)),
            };
            if written != f.size {
                return Err(format!("{} has the wrong size after unpacking.", f.name));
            }
        }
        out.flush().map_err(|e| format!("cannot write {}: {}", dest.display(), e))?;
        self.done += f.size;
        Ok(())
    }
}

fn uuid_hex(u: &[u8; 16]) -> String {
    u.iter().map(|b| format!("{:02x}", b)).collect()
}

#[derive(serde::Serialize)]
pub struct Imported {
    pub path: String,
    pub backup: Option<String>,
    pub base: Option<String>,
    pub extras: Vec<String>,
}

fn space(out: &Path, total: u64, available: Option<u64>) -> Result<(), String> {
    let need = total.saturating_add(ROOM_MARGIN);
    if available.is_some_and(|n| n >= need) { return Ok(()); }
    let free = available.map_or_else(|| "Free space is unknown".into(), |n| format!("{n} bytes free"));
    let mut msg = format!("{free}. Unpacking needs {} MiB free ({:.2} GB), including room to keep the previous copy.", need.div_ceil(1 << 20), need as f64 / 1e9);
    let old = sibling(out, ".old");
    let mut copies = Vec::new();
    if let Some(parent) = out.parent() {
        for entry in fs::read_dir(parent).into_iter().flatten().flatten() {
            let path = entry.path();
            if !entry.file_type().is_ok_and(|t| t.is_dir()) { continue; }
            if path == old || (path == out && !path.join(MARKER).is_file())
                || path.to_string_lossy().strip_prefix(old.to_string_lossy().as_ref())
                    .and_then(|s| s.strip_prefix('.')).is_some_and(|s| s.parse::<u64>().is_ok()) {
                copies.push(path.display().to_string());
            }
        }
    }
    if !copies.is_empty() {
        msg.push_str(&format!(" Check these copies. Remove only ones you no longer need: {}", copies.join(", ")));
    }
    Err(msg)
}

// Name missing subtrees as a unit (a removed DLC can contain thousands of files).
fn extras(old: &Path, new: &Path, rel: &Path, names: &mut Vec<String>) -> std::io::Result<()> {
    for entry in fs::read_dir(old.join(rel))? {
        let entry = entry?;
        let child = rel.join(entry.file_name());
        let kind = entry.file_type()?;
        let other = new.join(&child);
        if kind.is_dir() && other.is_dir() {
            extras(old, new, &child, names)?;
        } else if !kind.is_file() || !other.is_file() {
            names.push(crate::dump::fwd(&child));
        }
    }
    Ok(())
}

// Only this process knows a stage reached the end of unpacking. After a
// restart the marker still allows recovery of the old tree, never reuse.
static RETRY: std::sync::Mutex<Option<(PathBuf, String)>> = std::sync::Mutex::new(None);

fn retry_stage(partial: &Path, stamp: &str) -> bool {
    RETRY.lock().unwrap().take().is_some_and(|(p, s)| p == partial && s == stamp)
        && fs::read_to_string(partial.join(MARKER)).is_ok_and(|s| s.trim() == stamp)
}

pub fn extract(cfg: &crate::Config, nup_path: &Path, out: &Path, progress: &mut dyn FnMut(u64, u64, &str), cancel: &dyn Fn() -> bool) -> Result<Imported, String> {
    let mut file = File::open(nup_path).map_err(|e| format!("cannot open {}: {}", nup_path.display(), e))?;
    let nup = parse(&mut file)?;
    // ":dlc" marks unpacks that include the add-ons: a package with add-ons unpacked before they were extracted is unpacked again.
    let has_addons = nup.packages.iter().any(|p| p.kind == KIND_ADDON);
    let stamp = format!("{}:{}{}", uuid_hex(&nup.uuid), nup.file_size, if has_addons { ":dlc" } else { "" });
    recover(cfg, out)?;
    let mut result = Imported { path: crate::dump::fwd(out), backup: None, base: None, extras: Vec::new() };
    // (package, folder below the unpack) pairs for the base, the updates and the add-ons (the runtime serves dlc/ as [aoc] dir).
    let mut jobs: Vec<(&Package, PathBuf)> = Vec::new();
    for p in &nup.packages {
        match p.kind {
            KIND_BASE => jobs.push((p, PathBuf::from("base"))),
            KIND_UPDATE => jobs.push((p, Path::new("updates").join(p.version.to_string()))),
            KIND_ADDON => jobs.push((p, Path::new("dlc").join(format!("{:016X}", p.title_id)))),
            _ => {}
        }
    }
    if !jobs.iter().any(|(p, _)| p.kind != KIND_ADDON) {
        return Err("This .nup has no base game or update in it.".into());
    }
    let mut ex = Extractor { nup: &nup, src: BufReader::with_capacity(1 << 20, file), done: 0, total: 0, progress, cancel };
    for (p, _) in &jobs {
        for d in [p.exefs_dir, p.romfs_dir] {
            if d != NO_DIR && (d as usize) < nup.dirs.len() {
                ex.total = ex.total.saturating_add(ex.dir_total(d, 0));
            }
        }
    }

    let total = ex.total;
    let mut walk = |dest_root: &Path, check: bool| -> Result<(), String> {
        for (p, rel) in &jobs {
            if p.root_dir as usize >= nup.dirs.len() {
                return Err("The .nup package tree is invalid.".to_string());
            }
            for (d, name) in [(p.exefs_dir, "exefs"), (p.romfs_dir, "romfs")] {
                if d != NO_DIR {
                    if d as usize >= nup.dirs.len() {
                        return Err("The .nup package tree is invalid.".into());
                    }
                    ex.dir(d, &dest_root.join(rel).join(name), 0, check)?;
                }
            }
        }
        Ok(())
    };
    let builds = crate::builds_of(&crate::need_repo(cfg)?);
    let bases: Vec<PathBuf> = [&cfg.base_dump_dir, &cfg.dump_dir].into_iter()
        .filter(|s| !s.trim().is_empty()).map(PathBuf::from).collect();
    // A patch-only package cannot use the base it is about to replace.
    let mut patch = false;
    let mut complete = false;
    for (p, _) in &jobs {
        if p.kind == KIND_ADDON { continue; }
        let Some(dir) = nup.dirs.get(p.exefs_dir as usize) else { continue };
        let names: Vec<_> = (dir.first_child..dir.first_child.saturating_add(dir.child_count))
            .filter_map(|i| nup.children.get(i as usize))
            .filter_map(|&id| (id as usize).checked_sub(nup.dirs.len()).and_then(|i| nup.files.get(i)))
            .map(|f| f.name.as_str()).collect();
        patch |= names.contains(&"main") && crate::dump::EXEFS_FILES[1..].iter().all(|f| !names.contains(f));
        complete |= crate::dump::EXEFS_FILES.iter().all(|f| names.contains(f));
    }
    if patch && !complete { crate::dump::require_base(out, &builds, &bases)?; }
    let validate = |dir: &Path| {
        let report = crate::dump::scan_import(&crate::dump::fwd(dir), &builds, &bases, &cfg.game_build, Some(out));
        report.chosen.map(|c| c.base.map(|b| b.path).filter(|path| !Path::new(path).starts_with(dir))).ok_or_else(|| report.errors.join(" "))
    };
    if fs::read_to_string(out.join(MARKER)).is_ok_and(|s| s.trim() == stamp) && walk(out, true).is_ok() {
        result.base = validate(out)?;
        return Ok(result);
    }
    let partial = sibling(out, ".partial");
    let reuse = retry_stage(&partial, &stamp)
        && walk(&partial, true).is_ok() && validate(&partial).is_ok();
    if !reuse && partial.try_exists().map_err(|e| e.to_string())? {
        fs::remove_dir_all(&partial).map_err(|e| format!("Cannot clear {}: {e}", partial.display()))?;
    }
    if !reuse { space(out, total, out.parent().and_then(crate::diskspace::free_bytes))?; }
    fs::create_dir_all(&partial).map_err(|e| e.to_string())?;
    let mut finished = false;
    let res = (|| {
        if !reuse {
            walk(&partial, false)?;
        }
        result.base = validate(&partial)?;
        if !reuse { fs::write(partial.join(MARKER), &stamp).map_err(|e| e.to_string())?; }
        finished = true;
        if out.try_exists().map_err(|e| e.to_string())? {
            extras(out, &partial, Path::new(""), &mut result.extras).map_err(|e| e.to_string())?;
            let (index, old) = free_backup(out)?;
            fs::write(partial.join(PREVIOUS), index.to_string()).map_err(|e| e.to_string())?;
            swap_in(&partial, out, &old)?;
            let _ = fs::remove_file(out.join(PREVIOUS));
            result.backup = Some(crate::dump::fwd(&old));
        } else {
            crate::update::rename_retry(&partial, out).map_err(|e| e.to_string())?;
        }
        Ok::<_, String>(())
    })();
    if res.is_err() {
        if finished {
            *RETRY.lock().unwrap() = Some((partial.clone(), stamp));
        } else if !partial.join(MARKER).is_file() {
            let _ = fs::remove_dir_all(&partial);
        }
    }
    res?;
    (ex.progress)(ex.total, ex.total, "");
    Ok(result)
}

/// Free space kept beyond the new unpack's size before it is written beside the old one.
const ROOM_MARGIN: u64 = 1 << 30;

/// `out` with `suffix` after its last component (nup_dump -> nup_dump.partial).
fn sibling(out: &Path, suffix: &str) -> PathBuf {
    let name = out.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_else(|| "nup_dump".into());
    out.with_file_name(format!("{name}{suffix}"))
}

/// Puts the finished unpack `partial` in place of `out`: `out` moves to `old` first and back when the second move fails; `old` is
/// kept as a backup, including any files added by hand.
fn swap_in(partial: &Path, out: &Path, old: &Path) -> Result<(), String> {
    crate::update::rename_retry(out, old).map_err(|e| {
        format!("cannot replace {} (is the game running?): {e}; the earlier unpack was kept", out.display())
    })?;
    if let Err(e) = crate::update::rename_retry(partial, out) {
        let back = crate::update::rename_retry(old, out);
        return Err(match back {
            Ok(()) => format!("cannot move the new unpack to {}: {e}; the earlier unpack was kept", out.display()),
            Err(b) => format!("cannot move the new unpack to {}: {e}; the earlier unpack is in {} ({b})", out.display(), old.display()),
        });
    }
    Ok(())
}

// Each backup keeps its name for good. The completed stage records which
// sibling is being swapped, so startup never has to guess among backups.
const PREVIOUS: &str = ".nup_previous";

fn backup_path(out: &Path, index: u64) -> PathBuf {
    if index == 0 { sibling(out, ".old") } else { sibling(out, &format!(".old.{index}")) }
}

fn free_backup(out: &Path) -> Result<(u64, PathBuf), String> {
    for i in 0..=u64::MAX {
        let p = backup_path(out, i);
        match fs::symlink_metadata(&p) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok((i, p)),
            Err(e) => return Err(e.to_string()),
            Ok(_) => {}
        }
    }
    Err("No backup name available.".into())
}

pub fn recover(cfg: &crate::Config, out: &Path) -> Result<(), String> {
    let partial = sibling(out, ".partial");
    if out.try_exists().map_err(|e| e.to_string())? || !partial.join(MARKER).is_file() { return Ok(()); }
    let index = match fs::read_to_string(partial.join(PREVIOUS)) {
        Ok(text) => text.parse().map_err(|_| "Cannot determine the previous unpack.")?,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => 0,
        Err(e) => return Err(e.to_string()),
    };
    let old = backup_path(out, index);
    let canonical = |p: &Path| p.canonicalize().unwrap_or_else(|_| p.to_path_buf());
    if [&cfg.dump_dir, &cfg.base_dump_dir].iter().any(|s| canonical(Path::new(s.trim())).starts_with(canonical(&old))) {
        return Ok(());
    }
    recover_swap(out, &old)
}

/// A swap that stopped between its two moves (the launcher closed): the earlier unpack goes back to `out`.
fn recover_swap(out: &Path, old: &Path) -> Result<(), String> {
    if !out.try_exists().map_err(|e| e.to_string())? && old.try_exists().map_err(|e| e.to_string())? {
        crate::update::rename_retry(old, out).map_err(|e| format!("Cannot recover {} from {}: {e}", out.display(), old.display()))?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("obc_nup_{}_{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    #[test]
    fn a_missing_file_requires_another_unpack() {
        let dir = tmp("missing");
        let path = dir.join("main");
        fs::write(&path, b"test").unwrap();
        let nup = Nup {
            uuid: [0; 16], file_size: 4, packages: vec![], children: vec![1],
            dirs: vec![Dir { name: "base".into(), first_child: 0, child_count: 1 }],
            files: vec![FileNode { name: "main".into(), size: 4, extent_offset: 0, extent_size: 4, codec: 0 }],
        };
        let mut ex = Extractor { nup: &nup, src: BufReader::new(File::open(&path).unwrap()), done: 0, total: 4,
            progress: &mut |_, _, _| {}, cancel: &|| false };
        ex.dir(0, &dir, 0, true).unwrap();
        fs::remove_file(path).unwrap();
        assert!(ex.dir(0, &dir, 0, true).is_err());
        drop(ex);
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_failed_last_move_keeps_the_finished_stage_for_retry() {
        let d = tmp("retry");
        let partial = d.join("partial");
        fs::create_dir_all(&partial).unwrap();
        fs::write(partial.join(MARKER), "ready").unwrap();
        fs::create_dir(d.join("out")).unwrap();
        assert!(swap_in(&partial, &d.join("out"), &d.join("missing/old")).is_err());
        assert!(partial.join(MARKER).is_file());
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn a_marker_alone_cannot_authorize_stage_reuse_after_restart() {
        let d = tmp("marker");
        let stage = d.join("nup_dump.partial");
        fs::create_dir_all(&stage).unwrap();
        fs::write(stage.join(MARKER), "package").unwrap();
        assert!(!retry_stage(&stage, "package"));
        *RETRY.lock().unwrap() = Some((stage.clone(), "package".into()));
        assert!(retry_stage(&stage, "package"));
        assert!(!retry_stage(&stage, "package"));
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn staging_requires_known_space_and_recovery() {
        let d = tmp("recover");
        let saved = d.join("nup_dump.old.1");
        fs::create_dir_all(&saved).unwrap();
        for free in [None, Some(ROOM_MARGIN)] {
            let why = space(&d.join("nup_dump"), 1, free).unwrap_err();
            assert!(why.contains("1025 MiB") && why.contains("GB") && why.contains(saved.to_str().unwrap()));
        }
        assert!(recover_swap(&d.join("missing/out"), &d).is_err());
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn startup_only_recovers_an_interrupted_swap_and_leaves_selected_backups_alone() {
        let d = tmp("startup");
        let out = d.join("nup_dump");
        let partial = sibling(&out, ".partial");
        let old = sibling(&out, ".old");
        fs::create_dir_all(old.join("base")).unwrap();
        let cfg = crate::Config::default();
        recover(&cfg, &out).unwrap();
        assert!(!out.exists());
        fs::create_dir_all(&partial).unwrap();
        fs::write(partial.join(MARKER), "complete").unwrap();
        let chosen = crate::Config { base_dump_dir: crate::dump::fwd(&old.join("base")), ..Default::default() };
        recover(&chosen, &out).unwrap();
        assert!(old.exists() && !out.exists());
        let (n, next) = free_backup(&out).unwrap();
        assert_eq!(n, 1);
        fs::create_dir_all(next.join("updates")).unwrap();
        fs::write(partial.join(PREVIOUS), "1").unwrap();
        recover(&chosen, &out).unwrap();
        assert!(old.join("base").is_dir() && out.join("updates").is_dir());
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn swap_keeps_the_old_unpack_until_the_new_one_is_in_place() {
        let d = tmp("swap");
        let out = d.join("nup_dump");
        let (partial, old) = (sibling(&out, ".partial"), sibling(&out, ".old"));
        assert_eq!(partial, d.join("nup_dump.partial"));
        fs::create_dir_all(out.join("base")).unwrap();
        fs::write(out.join("base/f"), "old").unwrap();
        fs::create_dir_all(partial.join("base")).unwrap();
        fs::write(partial.join("base/f"), "new").unwrap();
        swap_in(&partial, &out, &old).unwrap();
        assert_eq!(fs::read_to_string(out.join("base/f")).unwrap(), "new");
        assert!(!partial.exists());
        assert_eq!(fs::read_to_string(old.join("base/f")).unwrap(), "old");
        fs::write(old.join("dlc"), "mine").unwrap();
        let mut names = Vec::new();
        extras(&old, &out, Path::new(""), &mut names).unwrap();
        assert_eq!(names, ["dlc"]);
        fs::remove_dir_all(&old).unwrap();
        // a swap that stopped between its moves: the earlier unpack comes back
        fs::rename(&out, &old).unwrap();
        recover_swap(&out, &old).unwrap();
        assert_eq!(fs::read_to_string(out.join("base/f")).unwrap(), "new");
        assert!(!old.exists());
        // nothing to recover: out stays as it is
        fs::create_dir_all(&old).unwrap();
        recover_swap(&out, &old).unwrap();
        assert_eq!(fs::read_to_string(out.join("base/f")).unwrap(), "new");
        let _ = fs::remove_dir_all(&d);
    }
}
