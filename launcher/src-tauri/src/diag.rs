// SPDX-License-Identifier: GPL-3.0-or-later
//! Bug report: one .zip the player attaches to a GitHub issue, made on their request (About page, the Play page's report card) and
//! saved in `<run folder>/bug-reports/`. Nothing is uploaded. It holds the game's log and crash files, both ini files, the runtime's
//! mod and GPU status files, the launcher's own settings, the tail of setup.log and an info.txt (versions, system, CPU, GPU, Set up
//! steps, mods). No saves and no game files; the log can hold file names and debug messages the game prints, as any log does. The
//! player's home folder (in each spelling), user name and PC name are replaced in every file (`<home>`, `<user>`, `<pc>`), so
//! paths stay readable without naming them.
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

/// A private word to replace: `whole` ones (names) only where no letter or digit touches them, so a user called "Ray" leaves
/// "array" alone and one called "user" leaves "user32.dll" alone.
pub struct Word {
    pub text: String,
    pub with: &'static str,
    pub whole: bool,
}

fn add_path(out: &mut Vec<Word>, v: &str, with: &'static str) {
    let v = v.trim_end_matches(['/', '\\']);
    if v.chars().count() < 4 {
        return;
    }
    for form in [v.replace('\\', "/"), v.replace('/', "\\"), v.replace('/', "\\").replace('\\', "\\\\")] {
        out.push(Word { text: form, with, whole: false });
    }
}

/// The 8.3 form of a path (C:\Users\KIMLEE~1), which tools put in TEMP paths. None when it has none or cannot be told.
#[cfg(windows)]
fn short_path(p: &str) -> Option<String> {
    use std::os::windows::ffi::{OsStrExt, OsStringExt};
    let wide: Vec<u16> = std::ffi::OsStr::new(p).encode_wide().chain(std::iter::once(0)).collect();
    let mut buf = vec![0u16; 1024];
    // SAFETY: wide is NUL-terminated; buf has the length passed
    let n = unsafe { windows_sys::Win32::Storage::FileSystem::GetShortPathNameW(wide.as_ptr(), buf.as_mut_ptr(), buf.len() as u32) } as usize;
    (n > 0 && n < buf.len()).then(|| std::ffi::OsString::from_wide(&buf[..n]).to_string_lossy().into_owned()).filter(|s| s != p)
}

/// What to replace in every file: the home folder in each spelling (both slashes, JSON-escaped, 8.3), then the user and PC names.
pub fn private_words() -> Vec<Word> {
    let mut out: Vec<Word> = Vec::new();
    for var in ["USERPROFILE", "HOME"] {
        if let Some(v) = std::env::var_os(var).map(|v| v.to_string_lossy().into_owned()) {
            add_path(&mut out, &v, "<home>");
            #[cfg(windows)]
            if let Some(short) = short_path(&v) {
                add_path(&mut out, &short, "<home>");
            }
        }
    }
    let mut names: Vec<(String, &'static str)> = Vec::new();
    for (var, with) in [("USERNAME", "<user>"), ("USER", "<user>"), ("COMPUTERNAME", "<pc>"), ("HOSTNAME", "<pc>")] {
        if let Some(v) = std::env::var_os(var) {
            names.push((v.to_string_lossy().trim().to_string(), with));
        }
    }
    // Linux rarely exports HOSTNAME
    if let Ok(h) = fs::read_to_string("/etc/hostname") {
        names.push((h.trim().to_string(), "<pc>"));
    }
    for (v, with) in names {
        // a name in Latin letters needs 3, one in other scripts (most Chinese names are 2 characters) needs 2
        let min = if v.is_ascii() { 3 } else { 2 };
        if v.chars().count() >= min {
            out.push(Word { text: v, with, whole: true });
        }
    }
    out.sort_by(|a, b| b.text.len().cmp(&a.text.len()));
    out.dedup_by(|a, b| a.text.eq_ignore_ascii_case(&b.text));
    out
}

/// Replaces every private word in one pass (a replacement is never searched again), the longest match first at each place,
/// ignoring ASCII case: Windows paths are not case-sensitive.
pub fn scrub(text: &str, words: &[Word]) -> String {
    let lower = text.to_ascii_lowercase(); // same byte offsets as text
    let lw: Vec<String> = words.iter().map(|w| w.text.to_ascii_lowercase()).collect();
    let bytes = text.as_bytes();
    let word_byte = |b: u8| b.is_ascii_alphanumeric() || b == b'_';
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    let mut last = 0;
    while i < text.len() {
        if !text.is_char_boundary(i) {
            i += 1;
            continue;
        }
        let hit = words.iter().zip(&lw).find(|(w, l)| {
            !l.is_empty()
                && lower[i..].starts_with(l.as_str())
                && (!w.whole || ((i == 0 || !word_byte(bytes[i - 1])) && bytes.get(i + l.len()).map_or(true, |b| !word_byte(*b))))
        });
        if let Some((w, l)) = hit {
            out.push_str(&text[last..i]);
            out.push_str(w.with);
            i += l.len();
            last = i;
        } else {
            i += 1;
        }
    }
    out.push_str(&text[last..]);
    out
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
/// One report at a time: two in the same second would share a file name.
static MAKING: std::sync::Mutex<()> = std::sync::Mutex::new(());

pub fn make(game_dir: &Path, parts: &[Part], info: &str, fallback: &Path) -> Result<Report, String> {
    let _one = MAKING.lock().unwrap_or_else(|e| e.into_inner());
    let words = private_words();
    // a run folder that cannot be written (Program Files) is often why a report is needed: the launcher's own folder then
    let mut dir = game_dir.join(DIR);
    if fs::create_dir_all(&dir).is_err() || !crate::diskspace::writable(&dir) {
        dir = fallback.join(DIR);
        fs::create_dir_all(&dir).map_err(|e| format!("Could not create {}: {e}", dir.display()))?;
    }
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
        let mut words = Vec::new();
        add_path(&mut words, "C:\\Users\\Kim Lee", "<home>");
        words.push(Word { text: "Kim Lee".into(), with: "<user>", whole: true });
        words.push(Word { text: "Ray".into(), with: "<user>", whole: true });
        words.push(Word { text: "home".into(), with: "<pc>", whole: true });
        words.push(Word { text: "李明".into(), with: "<user>", whole: true });
        words.sort_by(|a, b| b.text.len().cmp(&a.text.len()));
        let t = "dir c:\\users\\KIM LEE\\Games and C:/Users/Kim Lee/x, \"C:\\\\Users\\\\Kim Lee\\\\y\", by kim lee";
        assert_eq!(scrub(t, &words), "dir <home>\\Games and <home>/x, \"<home>\\\\y\", by <user>");
        // names only as whole words; a replacement is not searched again
        assert_eq!(scrub("array of Ray, ray.txt, x86_ray", &words), "array of <user>, <user>.txt, x86_ray");
        let mut w2 = Vec::new();
        add_path(&mut w2, "/home/ray", "<home>");
        w2.push(Word { text: "home".into(), with: "<pc>", whole: true });
        assert_eq!(scrub("/home/ray/x on home", &w2), "<home>/x on <pc>");
        // other scripts
        assert_eq!(scrub("存档 李明 save/000", &words), "存档 <user> save/000");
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
        let r = make(&d, &parts, "launcher 0.0.0", &d).unwrap();
        assert_eq!(r.files, vec!["info.txt", "a.ini", "big.log"]);
        let mut z = zip::ZipArchive::new(fs::File::open(&r.path).unwrap()).unwrap();
        let mut log = String::new();
        z.by_name("big.log").unwrap().read_to_string(&mut log).unwrap();
        assert!(log.starts_with("[bug report: only the last 8 MiB"));
        assert!(log.len() as u64 <= TAIL + 100);
        let _ = fs::remove_dir_all(&d);
    }
}
