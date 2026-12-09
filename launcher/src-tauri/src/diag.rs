// SPDX-License-Identifier: GPL-3.0-or-later
//! Bug report: one .zip the player attaches to a GitHub issue, made on their request (About page, the Play page's report card) and
//! saved in `<run folder>/bug-reports/`. Nothing is uploaded. It holds the game's log and crash files, both ini files, the runtime's
//! mod and GPU status files, the launcher's own settings, the tail of setup.log and an info.txt (versions, system, CPU, GPU, Set up
//! steps, mods). No saves, no dump, nothing from the game. The player's home folder, user name and PC name are replaced in every
//! file (`<home>`, `<user>`, `<pc>`), so paths stay readable without naming them.
//! The idea of a diagnostics package made inside the launcher is Playnite's ("About Playnite... > Create diagnostics package").

use serde::Serialize;
use std::fs;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

/// A log larger than this goes in as its last part: the end is where a crash or a freeze is.
const TAIL: u64 = 8 << 20;
pub const DIR: &str = "bug-reports";

#[derive(Serialize)]
pub struct Report {
    pub path: String,
    pub files: Vec<String>,
    pub bytes: u64,
}

/// A file to put in: its name in the zip and where it is.
pub struct Part {
    pub name: String,
    pub path: PathBuf,
}

/// What to replace in every file: the longest first, so a home folder goes before the user name inside it.
pub fn private_words() -> Vec<(String, &'static str)> {
    let mut out: Vec<(String, &'static str)> = Vec::new();
    for (var, with) in [("USERPROFILE", "<home>"), ("HOME", "<home>")] {
        if let Some(v) = std::env::var_os(var).map(|v| v.to_string_lossy().trim_end_matches(['/', '\\']).to_string()) {
            if v.len() >= 4 {
                out.push((v.replace('\\', "/"), with));
                out.push((v.replace('/', "\\"), with));
                out.push((v.replace('\\', "\\\\"), with)); // as JSON writes it
            }
        }
    }
    for (var, with) in [("USERNAME", "<user>"), ("USER", "<user>"), ("COMPUTERNAME", "<pc>"), ("HOSTNAME", "<pc>")] {
        if let Some(v) = std::env::var_os(var).map(|v| v.to_string_lossy().trim().to_string()) {
            // a very short name would match inside ordinary words
            if v.chars().count() >= 3 {
                out.push((v, with));
            }
        }
    }
    out.sort_by(|a, b| b.0.len().cmp(&a.0.len()));
    out.dedup_by(|a, b| a.0 == b.0);
    out
}

/// Replaces each word, ignoring ASCII case (Windows paths are not case-sensitive, and a user name shows up in either case).
pub fn scrub(text: &str, words: &[(String, &'static str)]) -> String {
    let mut s = text.to_string();
    for (w, with) in words {
        if w.is_empty() {
            continue;
        }
        let lower = s.to_ascii_lowercase();
        let lw = w.to_ascii_lowercase();
        let mut out = String::with_capacity(s.len());
        let mut last = 0;
        let mut from = 0;
        while let Some(i) = lower[from..].find(&lw).map(|i| i + from) {
            // ascii lowercasing keeps byte offsets, so i is a char boundary of s too
            out.push_str(&s[last..i]);
            out.push_str(with);
            last = i + lw.len();
            from = last;
        }
        out.push_str(&s[last..]);
        s = out;
    }
    s
}

/// The file's text, or its last TAIL bytes (from the next line start) with a note that the start was left out.
fn read_text(path: &Path) -> std::io::Result<String> {
    let mut f = fs::File::open(path)?;
    let len = f.metadata()?.len();
    let mut bytes = Vec::new();
    if len > TAIL {
        f.seek(SeekFrom::Start(len - TAIL))?;
        f.take(TAIL).read_to_end(&mut bytes)?;
        let cut = bytes.iter().position(|b| *b == b'\n').map(|i| i + 1).unwrap_or(0);
        let mut text = format!("[bug report: only the last {} MiB of {} MiB]\n", TAIL >> 20, len >> 20);
        text.push_str(&String::from_utf8_lossy(&bytes[cut..]));
        return Ok(text);
    }
    f.read_to_end(&mut bytes)?;
    Ok(String::from_utf8_lossy(&bytes).into_owned())
}

/// Seconds since 1970 as `YYYYMMDD-HHMMSS` (UTC), for the file name.
pub fn stamp(secs: u64) -> String {
    let days = (secs / 86_400) as i64;
    let rem = secs % 86_400;
    // days to civil date (Howard Hinnant's algorithm)
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    format!("{y:04}{m:02}{d:02}-{:02}{:02}{:02}", rem / 3600, rem / 60 % 60, rem % 60)
}

/// Writes the zip into `<game_dir>/bug-reports/`: `info` as info.txt, then each part that exists. Every text is scrubbed.
pub fn make(game_dir: &Path, parts: &[Part], info: &str) -> Result<Report, String> {
    let words = private_words();
    let dir = game_dir.join(DIR);
    fs::create_dir_all(&dir).map_err(|e| format!("Could not create {}: {e}", dir.display()))?;
    let secs = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    let mut path = dir.join(format!("ObeliskChamber-report-{}.zip", stamp(secs)));
    let mut n = 2;
    while path.exists() {
        path = dir.join(format!("ObeliskChamber-report-{}-{n}.zip", stamp(secs)));
        n += 1;
    }
    let tmp = path.with_extension("zip.tmp");
    let write = || -> Result<Vec<String>, String> {
        let f = fs::File::create(&tmp).map_err(|e| format!("Could not create {}: {e}", tmp.display()))?;
        let mut z = zip::ZipWriter::new(f);
        let opt = zip::write::SimpleFileOptions::default().compression_method(zip::CompressionMethod::Deflated);
        let mut names = vec!["info.txt".to_string()];
        z.start_file("info.txt", opt).map_err(|e| e.to_string())?;
        z.write_all(scrub(info, &words).as_bytes()).map_err(|e| e.to_string())?;
        for p in parts {
            let Ok(text) = read_text(&p.path) else { continue };
            z.start_file(p.name.as_str(), opt).map_err(|e| e.to_string())?;
            z.write_all(scrub(&text, &words).as_bytes()).map_err(|e| e.to_string())?;
            names.push(p.name.clone());
        }
        z.finish().map_err(|e| e.to_string())?;
        Ok(names)
    };
    let files = match write() {
        Ok(f) => f,
        Err(e) => {
            let _ = fs::remove_file(&tmp);
            return Err(format!("Could not write the bug report: {e}"));
        }
    };
    fs::rename(&tmp, &path).map_err(|e| format!("Could not write the bug report: {e}"))?;
    let bytes = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
    Ok(Report { path: crate::dump::fwd(&path), files, bytes })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn scrub_replaces_paths_and_names_in_any_case() {
        let words = vec![("C:\\Users\\Kim Lee".to_string(), "<home>"), ("C:/Users/Kim Lee".to_string(), "<home>"), ("Kim Lee".to_string(), "<user>")];
        let t = "dir c:\\users\\KIM LEE\\Games and C:/Users/Kim Lee/x, by kim lee";
        assert_eq!(scrub(t, &words), "dir <home>\\Games and <home>/x, by <user>");
        // nothing else changes, other scripts included
        assert_eq!(scrub("存档 save/000", &words), "存档 save/000");
    }

    #[test]
    fn stamp_is_a_utc_date() {
        assert_eq!(stamp(0), "19700101-000000");
        assert_eq!(stamp(1_765_249_200), "20251209-030000");
    }

    #[test]
    fn report_holds_info_and_existing_parts_and_a_log_tail() {
        let d = std::env::temp_dir().join(format!("fefw-diag-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        fs::write(d.join("a.ini"), "[fs]\nsave_dir = save\n").unwrap();
        let big = "x".repeat(1000) + "\n";
        fs::write(d.join("big.log"), big.repeat((TAIL as usize / big.len()) + 10)).unwrap();
        let parts = vec![
            Part { name: "a.ini".into(), path: d.join("a.ini") },
            Part { name: "missing.txt".into(), path: d.join("missing.txt") },
            Part { name: "big.log".into(), path: d.join("big.log") },
        ];
        let r = make(&d, &parts, "launcher 0.0.0").unwrap();
        assert_eq!(r.files, vec!["info.txt", "a.ini", "big.log"]);
        let mut z = zip::ZipArchive::new(fs::File::open(&r.path).unwrap()).unwrap();
        let mut log = String::new();
        z.by_name("big.log").unwrap().read_to_string(&mut log).unwrap();
        assert!(log.starts_with("[bug report: only the last 8 MiB"));
        assert!(log.len() as u64 <= TAIL + 100);
        let _ = fs::remove_dir_all(&d);
    }
}
