// SPDX-License-Identifier: GPL-3.0-or-later
//! Free disk space and whether a folder can be written, for the Setup and Play pages' warnings: Set up needs about 30 GB free the
//! first time (README), and a launcher unpacked into Program Files cannot write its own folder.

use std::path::Path;

/// Bytes free for this user on the drive that holds `dir` (or its nearest existing parent). None when it cannot be told.
pub fn free_bytes(dir: &Path) -> Option<u64> {
    let mut d = dir;
    while !d.exists() {
        d = d.parent()?;
    }
    free_in(d)
}

#[cfg(windows)]
fn free_in(dir: &Path) -> Option<u64> {
    use std::os::windows::ffi::OsStrExt;
    let wide: Vec<u16> = dir.as_os_str().encode_wide().chain(std::iter::once(0)).collect();
    let mut avail: u64 = 0;
    // SAFETY: wide is NUL-terminated and outlives the call; the two other outputs may be null
    let ok = unsafe { windows_sys::Win32::Storage::FileSystem::GetDiskFreeSpaceExW(wide.as_ptr(), &mut avail, std::ptr::null_mut(), std::ptr::null_mut()) };
    (ok != 0).then_some(avail)
}

#[cfg(unix)]
fn free_in(dir: &Path) -> Option<u64> {
    use std::os::unix::ffi::OsStrExt;
    let c = std::ffi::CString::new(dir.as_os_str().as_bytes()).ok()?;
    let mut st: libc::statvfs = unsafe { std::mem::zeroed() };
    // SAFETY: c is a valid C string and st a properly sized output
    let r = unsafe { libc::statvfs(c.as_ptr(), &mut st) };
    (r == 0).then(|| st.f_bavail as u64 * st.f_frsize as u64)
}

#[cfg(not(any(windows, unix)))]
fn free_in(_: &Path) -> Option<u64> {
    None
}

/// Whether a new file can be made in `dir` (made and removed at once). A folder that does not exist yet counts as writable when its
/// nearest existing parent is.
pub fn writable(dir: &Path) -> bool {
    let mut d = dir;
    while !d.exists() {
        match d.parent() {
            Some(p) => d = p,
            None => return false,
        }
    }
    let probe = d.join(format!(".oc-write-test-{}", std::process::id()));
    match std::fs::OpenOptions::new().write(true).create_new(true).open(&probe) {
        Ok(_) => {
            let _ = std::fs::remove_file(&probe);
            true
        }
        Err(e) => e.kind() == std::io::ErrorKind::AlreadyExists,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn temp_is_writable_and_has_space() {
        let t = std::env::temp_dir();
        assert!(writable(&t));
        assert!(writable(&t.join("not-there-yet").join("below")));
        assert!(free_bytes(&t).is_some_and(|b| b > 0));
    }
}
