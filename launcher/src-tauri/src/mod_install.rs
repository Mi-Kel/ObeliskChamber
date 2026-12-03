//! Installing a mod from an archive (.zip, .7z) or a folder into mods/, for the Mods page.
//!
//! Ported in idea and flow from metrist38/fefw-recomp #273 and #287 (launcher mod installer, GPL-3, as this project): the source is
//! looked into first (inspect: unpacked to a staging folder inside mods/, the mods in it listed), then the mods the player picked are
//! copied in, each flat as mods/<name>/ (install). Differences from theirs:
//! - the unpacked size is capped while copying, for zip as for 7z (their zip cap trusted the sizes the entries claimed);
//! - entry names with `:` (NTFS streams), Windows device names and over-long names are refused;
//! - a replaced mod keeps its mod.ini (the parts the player switched off), and nothing is renamed to fit an order: the Mods page's
//!   own reorder does that when the player asks for the new mod to win;
//! - no .rar (an outside tool would run on the archive) and no remote catalogue here;
//! - like theirs, everything a mod holds next to romfs/ and exefs/ is copied with it (a mod's own data folders, its manifest, README,
//!   LICENSE and source): only hidden entries, `__MACOSX` and links are left out;
//! - nothing happens while the game or Set up runs (main.rs).
//! Like Eden's installer, a pack holding several mods installs each as its own folder.

use std::collections::HashMap;
use std::fs::{self, File};
use std::io::{self, Read};
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;

use serde::{Deserialize, Serialize};

const MAX_FILES: usize = 100_000;
const MAX_BYTES: u64 = 8 * 1024 * 1024 * 1024; // 8 GiB unpacked
const MAX_NAME: usize = 100;
const STAGE_PREFIX: &str = ".oc-install-";
const MAX_DEPTH: usize = 5;

static NEXT: AtomicU64 = AtomicU64::new(1);

/// What a long step is doing (a download, unpacking an archive, copying mods in), for the Mods page's progress bar: the page asks
/// for it a few times a second while it waits (mods_progress). `total` is 0 when it isn't known (a .7z's unpacked size).
#[derive(Serialize, Clone, Debug, Default)]
pub struct Progress {
    pub stage: String,
    pub done: u64,
    pub total: u64,
}

static PROGRESS: Mutex<Option<Progress>> = Mutex::new(None);

pub fn progress() -> Option<Progress> {
    PROGRESS.lock().ok().and_then(|p| p.clone())
}

pub(crate) fn set_progress(stage: &str, done: u64, total: u64) {
    if let Ok(mut p) = PROGRESS.lock() {
        *p = Some(Progress { stage: stage.into(), done, total });
    }
}

fn add_progress(n: u64) {
    if let Ok(mut p) = PROGRESS.lock() {
        if let Some(p) = p.as_mut() {
            p.done += n;
        }
    }
}

/// Clears the progress when the step ends, however it ends.
pub(crate) struct ProgressScope;

impl Drop for ProgressScope {
    fn drop(&mut self) {
        if let Ok(mut p) = PROGRESS.lock() {
            *p = None;
        }
    }
}

struct Session {
    /// Where the mods are read from: the staging folder of an archive, or the source folder itself.
    root: PathBuf,
    /// The staging folder to remove afterwards (archives only).
    staging: Option<PathBuf>,
    /// A download from the Browse tab (mod_browse.rs): what to write into the installed mod, and the download folder to remove.
    remote: Option<Remote>,
}

/// What the Browse tab knows about a downloaded mod: written into each installed mod as mod.json (when the mod has none),
/// source.json (where it came from, for "update available") and its thumbnail (when it has none).
pub struct Remote {
    pub name: String,
    pub version: Option<String>,
    pub author: Option<String>,
    pub description: Option<String>,
    pub source: serde_json::Value,
    pub thumb: Option<PathBuf>,
    pub download_dir: PathBuf,
}

impl Drop for Session {
    fn drop(&mut self) {
        if let Some(r) = &self.remote {
            let _ = fs::remove_dir_all(&r.download_dir);
        }
    }
}

static SESSIONS: Mutex<Option<HashMap<String, Session>>> = Mutex::new(None);

fn with_sessions<R>(f: impl FnOnce(&mut HashMap<String, Session>) -> R) -> R {
    let mut g = SESSIONS.lock().unwrap_or_else(|e| e.into_inner());
    f(g.get_or_insert_with(HashMap::new))
}

#[derive(Serialize, Debug)]
pub struct Candidate {
    /// The mod's folder inside the source, `/` between parts ("" for the source's top).
    pub rel: String,
    /// The folder name suggested under mods/.
    pub name: String,
    pub has_romfs: bool,
    pub has_exefs: bool,
    pub patches: u32,
    pub dlls: u32,
    pub files: u64,
    pub bytes: u64,
    /// A mod of that name is already installed (installing it again replaces it, keeping its mod.ini).
    pub exists: bool,
}

#[derive(Serialize, Debug)]
pub struct Preview {
    pub session: String,
    pub source: String,
    pub candidates: Vec<Candidate>,
}

#[derive(Deserialize)]
pub struct Pick {
    pub rel: String,
    pub name: String,
}

#[derive(Serialize, Debug)]
pub struct Installed {
    pub names: Vec<String>,
    /// One of them has exefs patches or hooks: Setup has to build the game again.
    pub needs_setup: bool,
    /// Something that did not work after the mods were installed (moving them to the top), for the page to show.
    pub note: Option<String>,
}

/// An archive entry's path, refused if it could leave the staging folder or name something Windows treats specially.
fn safe_rel(name: &str) -> Option<PathBuf> {
    let norm = name.replace('\\', "/");
    let mut out = PathBuf::new();
    for c in Path::new(&norm).components() {
        match c {
            Component::Normal(s) => {
                let s = s.to_str()?;
                if s.contains(':') || s.len() > 255 || is_device_name(s) || s.ends_with('.') || s.ends_with(' ') {
                    return None;
                }
                out.push(s);
            }
            Component::CurDir => {}
            _ => return None,
        }
    }
    (!out.as_os_str().is_empty()).then_some(out)
}

fn is_device_name(s: &str) -> bool {
    let stem = s.split('.').next().unwrap_or("").trim_end().to_ascii_uppercase();
    matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$")
        || (stem.len() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem.as_bytes()[3].is_ascii_digit())
}

/// Copies at most `left` bytes from `r` into a new file; the error names the cap when the entry is larger.
fn copy_capped(r: &mut dyn Read, out: &Path, left: u64) -> Result<u64, String> {
    if let Some(p) = out.parent() {
        fs::create_dir_all(p).map_err(|e| format!("Could not create a folder: {e}"))?;
    }
    let mut f = File::create(out).map_err(|e| format!("Could not unpack a file: {e}"))?;
    let mut r = r.take(left.saturating_add(1));
    let mut buf = [0u8; 64 * 1024];
    let mut n = 0u64;
    loop {
        let k = match r.read(&mut buf) {
            Ok(0) => break,
            Ok(k) => k,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(format!("Could not unpack a file: {e}")),
        };
        io::Write::write_all(&mut f, &buf[..k]).map_err(|e| format!("Could not unpack a file: {e}"))?;
        n += k as u64;
        add_progress(k as u64);
        if n > left {
            return Err("The archive unpacks to more than 8 GB: not installed.".into());
        }
    }
    Ok(n)
}

fn unpack_zip(archive: &Path, dest: &Path) -> Result<(), String> {
    let f = File::open(archive).map_err(|e| format!("Could not open the archive: {e}"))?;
    let mut zip = zip::ZipArchive::new(f).map_err(|e| format!("Not a .zip archive this launcher can read: {e}"))?;
    if zip.len() > MAX_FILES {
        return Err("The archive holds too many files.".into());
    }
    // for the progress bar only: the sizes the entries claim (the copy itself is capped whatever they say)
    let claimed: u64 = (0..zip.len()).filter_map(|i| zip.by_index_raw(i).ok().map(|e| e.size())).fold(0u64, |a, b| a.saturating_add(b));
    set_progress("unpack", 0, claimed.min(MAX_BYTES));
    let mut total = 0u64;
    for i in 0..zip.len() {
        let mut e = zip.by_index(i).map_err(|e| format!("Could not read the archive: {e}"))?;
        if e.is_symlink() {
            continue;
        }
        let Some(rel) = safe_rel(e.name()) else { return Err(format!("The archive holds an unsafe path ({}): not installed.", e.name())) };
        let out = dest.join(rel);
        if e.is_dir() {
            fs::create_dir_all(&out).map_err(|e| format!("Could not create a folder: {e}"))?;
            continue;
        }
        total += copy_capped(&mut e, &out, MAX_BYTES - total)?;
    }
    Ok(())
}

fn unpack_7z(archive: &Path, dest: &Path) -> Result<(), String> {
    let mut files = 0usize;
    let mut total = 0u64;
    let mut why: Option<String> = None;
    set_progress("unpack", 0, 0);
    let res = sevenz_rust2::decompress_file_with_extract_fn(archive, dest, |entry, reader, _| {
        let fail = |w: &mut Option<String>, m: String| {
            *w = Some(m.clone());
            Err(sevenz_rust2::Error::Other(m.into()))
        };
        if entry.is_anti_item() {
            return Ok(true);
        }
        let Some(rel) = safe_rel(entry.name()) else { return fail(&mut why, format!("The archive holds an unsafe path ({}): not installed.", entry.name())) };
        let out = dest.join(rel);
        if entry.is_directory() {
            fs::create_dir_all(&out).map_err(|e| sevenz_rust2::Error::Io(e, "".into()))?;
            return Ok(true);
        }
        files += 1;
        if files > MAX_FILES {
            return fail(&mut why, "The archive holds too many files.".into());
        }
        match copy_capped(reader, &out, MAX_BYTES - total) {
            Ok(n) => total += n,
            Err(m) => return fail(&mut why, m),
        }
        Ok(true)
    });
    if let Some(m) = why {
        return Err(m);
    }
    res.map_err(|e| format!("Could not unpack the .7z archive: {e}"))
}

/// Removes links an unpacker may have made (junctions, symlinks), so nothing in the staging folder points outside it.
fn drop_links(dir: &Path) {
    let Ok(rd) = fs::read_dir(dir) else { return };
    for e in rd.flatten() {
        let Ok(ft) = e.file_type() else { continue };
        if ft.is_symlink() {
            let _ = fs::remove_file(e.path()).or_else(|_| fs::remove_dir(e.path()));
        } else if ft.is_dir() {
            drop_links(&e.path());
        }
    }
}

fn child_ci(dir: &Path, want: &str) -> Option<PathBuf> {
    fs::read_dir(dir).ok()?.flatten().find_map(|e| {
        let ft = e.file_type().ok()?;
        (ft.is_dir() && !ft.is_symlink() && e.file_name().to_string_lossy().eq_ignore_ascii_case(want)).then(|| e.path())
    })
}

/// The mods inside a source: folders holding romfs/ or exefs/ (any case), up to 5 levels down; a mod's own folders are not searched
/// further (as the runtime does), hidden ones, `__MACOSX` and other titles' ID folders are skipped.
fn find_mods(root: &Path) -> Vec<(String, PathBuf)> {
    let mut out = Vec::new();
    fn rec(d: &Path, rel: &str, depth: usize, out: &mut Vec<(String, PathBuf)>) {
        if child_ci(d, "romfs").is_some() || child_ci(d, "exefs").is_some() {
            out.push((rel.to_string(), d.to_path_buf()));
            return;
        }
        if depth >= MAX_DEPTH {
            return;
        }
        let Ok(rd) = fs::read_dir(d) else { return };
        let mut subs: Vec<_> = rd.flatten().filter(|e| e.file_type().map(|t| t.is_dir() && !t.is_symlink()).unwrap_or(false)).collect();
        subs.sort_by_key(|e| e.file_name());
        for e in subs {
            let n = e.file_name().to_string_lossy().into_owned();
            if n.starts_with('.') || n == "__MACOSX" {
                continue;
            }
            if n.len() == 16 && n.bytes().all(|c| c.is_ascii_hexdigit()) && u64::from_str_radix(&n, 16).ok() != Some(crate::setup::PROGRAM_ID) {
                continue;
            }
            let r = if rel.is_empty() { n.clone() } else { format!("{rel}/{n}") };
            rec(&e.path(), &r, depth + 1, out);
        }
    }
    rec(root, "", 0, &mut out);
    out
}

/// A folder name for mods/: what the player typed, made safe (no path separators or reserved characters, not hidden, not too long).
pub fn clean_name(raw: &str) -> String {
    let mut s: String = raw
        .chars()
        .map(|c| if c.is_control() || matches!(c, '/' | '\\' | ':' | '*' | '?' | '"' | '<' | '>' | '|') { ' ' } else { c })
        .collect::<String>()
        .split_whitespace()
        .collect::<Vec<_>>()
        .join(" ");
    s = s.trim_start_matches('.').trim_end_matches(['.', ' ']).to_string();
    if s.chars().count() > MAX_NAME {
        s = s.chars().take(MAX_NAME).collect::<String>().trim_end_matches(['.', ' ']).to_string();
    }
    if s.is_empty() || is_device_name(&s) {
        s = format!("Mod {s}").trim().to_string();
    }
    s
}

/// The suggested name of a mod found at `rel` in a source called `stem`: mod.json's name, else the mod's folder name, else (a title-ID
/// folder or the source's top) the source's name.
fn suggest(dir: &Path, rel: &str, stem: &str) -> String {
    #[derive(Deserialize, Default)]
    struct M {
        name: Option<String>,
    }
    let m: M = fs::read(dir.join("mod.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
    if let Some(n) = m.name.filter(|n| !n.trim().is_empty()) {
        return clean_name(&n);
    }
    let leaf = rel.rsplit('/').next().unwrap_or("");
    let leaf = if leaf.len() == 16 && leaf.bytes().all(|c| c.is_ascii_hexdigit()) { "" } else { leaf };
    let leaf = if leaf.eq_ignore_ascii_case("contents") || leaf.eq_ignore_ascii_case("atmosphere") { "" } else { leaf };
    clean_name(if leaf.is_empty() { stem } else { leaf })
}

fn stats(dir: &Path) -> (u64, u64, u32, u32) {
    let (mut files, mut bytes, mut patches, mut dlls) = (0u64, 0u64, 0u32, 0u32);
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_symlink() {
                continue;
            }
            if ft.is_dir() {
                stack.push(e.path());
            } else {
                files += 1;
                bytes += e.metadata().map(|m| m.len()).unwrap_or(0);
                match e.path().extension().map(|x| x.to_string_lossy().to_ascii_lowercase()).as_deref() {
                    Some("ips" | "ips32" | "pchtxt" | "sites") => patches += 1,
                    Some("dll") => dlls += 1,
                    _ => {}
                }
            }
        }
    }
    (files, bytes, patches, dlls)
}

/// Left over by a launcher that closed half way (called under the write lock, so no install of this launcher is running): staging
/// folders of sessions that are not open any more and half-copied new mods are removed; a mod that was being replaced
/// (`.oc-install-old-<pid>-<n>-<name>`) gets its name back if no folder took it, else is removed.
fn clean_stale(mods_dir: &Path) {
    let open: Vec<PathBuf> = with_sessions(|s| s.values().filter_map(|x| x.staging.clone()).collect());
    let Ok(rd) = fs::read_dir(mods_dir) else { return };
    for e in rd.flatten() {
        let n = e.file_name().to_string_lossy().into_owned();
        let Some(rest) = n.strip_prefix(STAGE_PREFIX) else { continue };
        if open.contains(&e.path()) {
            continue;
        }
        if let Some(tail) = rest.strip_prefix("old-") {
            // old-<pid>-<n>-<name>
            let name = tail.splitn(3, '-').nth(2).unwrap_or("");
            if !name.is_empty() && !mods_dir.join(name).exists() && fs::rename(e.path(), mods_dir.join(name)).is_ok() {
                continue;
            }
        }
        let _ = fs::remove_dir_all(e.path());
    }
}

/// Looks into an archive or a folder and lists the mods in it. An archive is unpacked into mods/.oc-install-N/ (the runtime skips
/// hidden folders), which stays until install or cancel.
pub fn inspect(mods_dir: &Path, source: &Path) -> Result<Preview, String> {
    inspect_with(mods_dir, source, None)
}

/// inspect() of an archive the Browse tab downloaded; its download folder goes when the session ends (or now, on an error).
pub fn inspect_remote(mods_dir: &Path, archive: &Path, remote: Remote) -> Result<Preview, String> {
    let dl = remote.download_dir.clone();
    let r = inspect_with(mods_dir, archive, Some(remote));
    if r.is_err() {
        let _ = fs::remove_dir_all(dl);
    }
    r
}

fn inspect_with(mods_dir: &Path, source: &Path, remote: Option<Remote>) -> Result<Preview, String> {
    let _g = crate::mods::write_lock();
    let _p = ProgressScope;
    fs::create_dir_all(mods_dir).map_err(|e| format!("Could not create the mods folder: {e}"))?;
    clean_stale(mods_dir);
    let stem = source.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_else(|| "Mod".into());
    let (root, staging) = if source.is_dir() {
        let (cs, cm) = (source.canonicalize().map_err(|e| e.to_string())?, mods_dir.canonicalize().map_err(|e| e.to_string())?);
        if cs.starts_with(&cm) || cm.starts_with(&cs) {
            return Err("Choose a folder outside the mods folder (a mod already in it is already installed).".into());
        }
        (source.to_path_buf(), None)
    } else {
        let ext = source.extension().map(|e| e.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
        let id = NEXT.fetch_add(1, Ordering::Relaxed);
        let stage = mods_dir.join(format!("{STAGE_PREFIX}{}-{id}", std::process::id()));
        fs::create_dir_all(&stage).map_err(|e| format!("Could not create a staging folder: {e}"))?;
        let r = match ext.as_str() {
            "zip" => unpack_zip(source, &stage),
            "7z" => unpack_7z(source, &stage),
            "rar" => Err("RAR archives are not supported: unpack it with your archive tool and install the folder.".into()),
            _ => Err("Choose a .zip or .7z archive, or a folder.".into()),
        };
        if let Err(e) = r {
            let _ = fs::remove_dir_all(&stage);
            return Err(e);
        }
        drop_links(&stage);
        (stage.clone(), Some(stage))
    };
    let found = find_mods(&root);
    if found.is_empty() {
        if let Some(s) = &staging {
            let _ = fs::remove_dir_all(s);
        }
        return Err("No mod found in it: a mod is a folder holding romfs and/or exefs.".into());
    }
    // installed top-level folders by their plain name (no `-`/`_` off prefix, no NN- order prefix): installing a mod of that name
    // again replaces that folder, under its own name, so its place in the order and its on / off stay
    let installed: Vec<(String, String)> = fs::read_dir(mods_dir)
        .map(|rd| {
            rd.flatten()
                .filter(|e| e.path().is_dir())
                .map(|e| e.file_name().to_string_lossy().into_owned())
                .filter(|n| !n.starts_with('.'))
                .map(|n| (crate::mods::strip_order_prefix(n.trim_start_matches(['-', '_'])).to_ascii_lowercase(), n))
                .collect()
        })
        .unwrap_or_default();
    let mut candidates = Vec::new();
    for (rel, dir) in found {
        let plain = suggest(&dir, &rel, &stem);
        let same = installed.iter().find(|(p, _)| *p == plain.to_ascii_lowercase()).map(|(_, n)| n.clone());
        let name = same.clone().unwrap_or(plain);
        let (files, bytes, patches, dlls) = stats(&dir);
        candidates.push(Candidate {
            exists: same.is_some(),
            has_romfs: child_ci(&dir, "romfs").is_some(),
            has_exefs: child_ci(&dir, "exefs").is_some(),
            patches,
            dlls,
            files,
            bytes,
            rel,
            name,
        });
    }
    let session = format!("s{}", NEXT.fetch_add(1, Ordering::Relaxed));
    // a download holding a single mod takes the name it has on its page (over its mod.json's), so the same mod downloaded again
    // finds and replaces the folder it was installed to
    if let Some(r) = &remote {
        if candidates.len() == 1 && !candidates[0].exists {
            let plain = clean_name(&r.name);
            if let Some((_, n)) = installed.iter().find(|(p, _)| *p == plain.to_ascii_lowercase()) {
                candidates[0].name = n.clone();
                candidates[0].exists = true;
            } else {
                candidates[0].name = plain;
            }
        }
    }
    with_sessions(|s| s.insert(session.clone(), Session { root, staging, remote }));
    Ok(Preview { session, source: source.to_string_lossy().into_owned(), candidates })
}

pub fn cancel(session: &str) {
    let _g = crate::mods::write_lock();
    cancel_locked(session);
}

fn cancel_locked(session: &str) {
    if let Some(mut s) = with_sessions(|m| m.remove(session)) {
        // Session has a Drop (it removes a download's folder), so the staging folder is taken out, not moved out
        if let Some(st) = s.staging.take() {
            let _ = fs::remove_dir_all(st);
        }
    }
}

fn copy_tree(src: &Path, dst: &Path) -> Result<(), String> {
    fs::create_dir_all(dst).map_err(|e| format!("Could not create a folder: {e}"))?;
    for e in fs::read_dir(src).map_err(|e| format!("Could not read {}: {e}", src.display()))?.flatten() {
        let ft = e.file_type().map_err(|e| e.to_string())?;
        if ft.is_symlink() {
            continue;
        }
        let to = dst.join(e.file_name());
        if ft.is_dir() {
            copy_tree(&e.path(), &to)?;
        } else {
            let n = fs::copy(e.path(), &to).map_err(|e| format!("Could not copy a file: {e}"))?;
            add_progress(n);
        }
    }
    Ok(())
}

/// What of a mod's folder is copied besides romfs/ and exefs/: every other top-level file and folder (a code mod's own data folder,
/// mod.json, mod.ini, thumbnails, README, LICENSE, ...), except hidden entries (`.git`, our own staging folders), `__MACOSX` and links.
/// The game and the launcher only read romfs/ and exefs/ and the manifest files, so the rest costs disk space only; but a mod that
/// reads its own folder at run time (a DLL loading `<mod>/data/...`) works only if the folder is still there.
fn extra_entries(src: &Path) -> Vec<(std::ffi::OsString, PathBuf, bool)> {
    let Ok(rd) = fs::read_dir(src) else { return Vec::new() };
    let mut out: Vec<_> = rd
        .flatten()
        .filter_map(|e| {
            let ft = e.file_type().ok()?;
            let n = e.file_name();
            let ns = n.to_string_lossy();
            let is_part = ns.eq_ignore_ascii_case("romfs") || ns.eq_ignore_ascii_case("exefs");
            (!ft.is_symlink() && !is_part && !ns.starts_with('.') && ns != "__MACOSX").then(|| (n, e.path(), ft.is_dir()))
        })
        .collect();
    out.sort_by(|a, b| a.0.cmp(&b.0));
    out
}

/// Copies one mod in: its romfs/ and exefs/ (named in lower case, as the game looks for them) and everything else it holds (see
/// extra_entries), into a new folder first; then a mod already there of that name is swapped out (its mod.ini kept), and the new one
/// takes its place.
fn install_one(mods_dir: &Path, src: &Path, name: &str) -> Result<(), String> {
    let target = mods_dir.join(name);
    let tmp = mods_dir.join(format!("{STAGE_PREFIX}new-{}-{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
    let r = (|| {
        for part in ["romfs", "exefs"] {
            if let Some(d) = child_ci(src, part) {
                copy_tree(&d, &tmp.join(part))?;
            }
        }
        fs::create_dir_all(&tmp).map_err(|e| e.to_string())?;
        for (n, p, is_dir) in extra_entries(src) {
            if is_dir {
                copy_tree(&p, &tmp.join(&n))?;
            } else {
                let k = fs::copy(&p, tmp.join(&n)).map_err(|e| format!("Could not copy {}: {e}", n.to_string_lossy()))?;
                add_progress(k);
            }
        }
        if target.exists() {
            if target.join("mod.ini").is_file() {
                fs::copy(target.join("mod.ini"), tmp.join("mod.ini")).map_err(|e| format!("Could not keep mod.ini: {e}"))?;
            }
            let old = mods_dir.join(format!("{STAGE_PREFIX}old-{}-{}-{name}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
            fs::rename(&target, &old).map_err(|e| format!("Could not replace {name} (is a file of it open?): {e}"))?;
            if let Err(e) = fs::rename(&tmp, &target) {
                let _ = fs::rename(&old, &target);
                return Err(format!("Could not replace {name}: {e}"));
            }
            let _ = fs::remove_dir_all(&old);
        } else {
            fs::rename(&tmp, &target).map_err(|e| format!("Could not install {name}: {e}"))?;
        }
        Ok(())
    })();
    if r.is_err() {
        let _ = fs::remove_dir_all(&tmp);
    }
    r
}

/// Installs the picked mods of a session under the names given, then ends the session.
pub fn install(mods_dir: &Path, session: &str, picks: &[Pick]) -> Result<Installed, String> {
    let _g = crate::mods::write_lock();
    let (root, meta) = with_sessions(|m| {
        m.get(session).map(|s| {
            let meta = s.remote.as_ref().map(|r| {
                let mut j = serde_json::json!({ "name": r.name });
                if let Some(v) = &r.version { j["version"] = v.clone().into(); }
                if let Some(v) = &r.author { j["author"] = v.clone().into(); }
                if let Some(v) = &r.description { j["description"] = v.clone().into(); }
                (j, r.source.clone(), r.thumb.clone())
            });
            (s.root.clone(), meta)
        })
    })
    .ok_or("That install was cancelled or has finished: look into the source again.")?;
    let mut names = Vec::new();
    let mut seen = std::collections::HashSet::new();
    for p in picks {
        let name = clean_name(&p.name);
        if name != p.name.trim() {
            return Err(format!("\"{}\" cannot be a folder name: try \"{name}\".", p.name));
        }
        if !seen.insert(name.to_ascii_lowercase()) {
            return Err(format!("Two mods would both be named {name}."));
        }
        let rel = if p.rel.is_empty() { PathBuf::new() } else { safe_rel(&p.rel).ok_or("That mod is not in the source.")? };
        names.push((name, root.join(rel)));
    }
    let mut done = Vec::new();
    let mut needs_setup = false;
    let _p = ProgressScope;
    // what install_one copies: romfs/, exefs/ and the mod's other folders and files (for the progress bar)
    let part_bytes = |src: &Path| {
        let parts = ["romfs", "exefs"].iter().filter_map(|p| child_ci(src, p)).map(|d| stats(&d).1).sum::<u64>();
        parts + extra_entries(src).iter().map(|(_, p, d)| if *d { stats(p).1 } else { fs::metadata(p).map(|m| m.len()).unwrap_or(0) }).sum::<u64>()
    };
    set_progress("install", 0, names.iter().map(|(_, src)| part_bytes(src.as_path())).sum());
    for (name, src) in &names {
        if !(child_ci(src, "romfs").is_some() || child_ci(src, "exefs").is_some()) {
            return Err(format!("{name}: that mod is not in the source any more."));
        }
        needs_setup |= stats(src).2 > 0;
        install_one(mods_dir, src, name).map_err(|e| if done.is_empty() { e } else { format!("{e} ({} installed before it)", done.len()) })?;
        if let Some((manifest, source, thumb)) = &meta {
            let dir = mods_dir.join(name);
            if !dir.join("mod.json").exists() {
                let _ = fs::write(dir.join("mod.json"), serde_json::to_vec_pretty(manifest).unwrap_or_default());
            }
            let _ = fs::write(dir.join("source.json"), serde_json::to_vec_pretty(source).unwrap_or_default());
            let has_thumb = ["png", "jpg", "jpeg", "webp"].iter().any(|e| dir.join(format!("thumb.{e}")).exists());
            if let (false, Some(t)) = (has_thumb, thumb) {
                if let Some(n) = t.file_name() {
                    let _ = fs::copy(t, dir.join(n));
                }
            }
        }
        done.push(name.clone());
    }
    cancel_locked(session);
    Ok(Installed { names: done, needs_setup, note: None })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    fn tmp(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc-install-test-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn zip_of(path: &Path, files: &[(&str, &[u8])]) {
        let f = File::create(path).unwrap();
        let mut z = zip::ZipWriter::new(f);
        for (n, b) in files {
            z.start_file(*n, zip::write::SimpleFileOptions::default()).unwrap();
            z.write_all(b).unwrap();
        }
        z.finish().unwrap();
    }

    #[test]
    fn names_are_made_safe() {
        assert_eq!(clean_name("My: Mod/2"), "My Mod 2");
        assert_eq!(clean_name(".hidden"), "hidden");
        assert_eq!(clean_name("CON"), "Mod CON");
        assert_eq!(clean_name("2-in-1 Pack"), "2-in-1 Pack");
        assert!(safe_rel("../x").is_none());
        assert!(safe_rel("a/b:stream").is_none());
        assert!(safe_rel("C:/x").is_none());
        assert!(safe_rel("nul.txt").is_none());
        assert_eq!(safe_rel("a\\b").unwrap(), PathBuf::from("a").join("b"));
    }

    #[test]
    fn pack_with_two_mods_installs_both_and_keeps_mod_ini() {
        let g = tmp("pack");
        let mods = g.join("mods");
        let arc = g.join("Pack.zip");
        zip_of(&arc, &[("Pack/A/RomFS/data/x.bin", b"1"), ("Pack/A/mod.json", br#"{"name":"Alpha"}"#), ("Pack/B/exefs/p.pchtxt", b"@nsobid 00")]);
        let pv = inspect(&mods, &arc).unwrap();
        assert_eq!(pv.candidates.len(), 2);
        assert_eq!(pv.candidates[0].name, "Alpha");
        assert_eq!(pv.candidates[1].name, "B");
        // an installed Alpha with a part switched off: replacing it keeps that
        fs::create_dir_all(mods.join("Alpha/romfs")).unwrap();
        fs::write(mods.join("Alpha/mod.ini"), "romfs = off\n").unwrap();
        let picks: Vec<Pick> = pv.candidates.iter().map(|c| Pick { rel: c.rel.clone(), name: c.name.clone() }).collect();
        let r = install(&mods, &pv.session, &picks).unwrap();
        assert_eq!(r.names, vec!["Alpha", "B"]);
        assert!(r.needs_setup);
        assert!(mods.join("Alpha/romfs/data/x.bin").is_file());
        assert!(fs::read_to_string(mods.join("Alpha/mod.ini")).unwrap().contains("romfs = off"));
        assert!(mods.join("B/exefs/p.pchtxt").is_file());
        // the staging folder is gone
        assert!(fs::read_dir(&mods).unwrap().flatten().all(|e| !e.file_name().to_string_lossy().starts_with('.')));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mods_other_folders_and_files_are_kept() {
        let g = tmp("keep");
        let mods = g.join("mods");
        let arc = g.join("Chars.zip");
        zip_of(
            &arc,
            &[
                ("Chars/romfs/data/x.bin", b"1"),
                ("Chars/exefs/loader.dll", b"d"),
                ("Chars/charloader/delta.jsonl", b"{}"),
                ("Chars/charloader/data/t.bin", b"2"),
                ("Chars/emblemweave.json", b"{}"),
                ("Chars/LICENSE", b"gpl"),
                ("Chars/README.md", b"hi"),
                ("Chars/source/gen.py", b"print()"),
                ("Chars/.git/config", b"x"),
                ("__MACOSX/Chars/._x", b"x"),
            ],
        );
        let pv = inspect(&mods, &arc).unwrap();
        assert_eq!(pv.candidates.len(), 1);
        let picks = vec![Pick { rel: pv.candidates[0].rel.clone(), name: "Chars".into() }];
        install(&mods, &pv.session, &picks).unwrap();
        let m = mods.join("Chars");
        for f in ["romfs/data/x.bin", "exefs/loader.dll", "charloader/delta.jsonl", "charloader/data/t.bin", "emblemweave.json", "LICENSE", "README.md", "source/gen.py"] {
            assert!(m.join(f).is_file(), "{f} kept");
        }
        assert!(!m.join(".git").exists());
        assert!(!mods.join("__MACOSX").exists());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mod_with_only_romfs_and_exefs_installs_as_before() {
        let g = tmp("plain");
        let mods = g.join("mods");
        let arc = g.join("Plain.zip");
        zip_of(&arc, &[("RomFS/a/b.bin", b"1"), ("ExeFS/p.pchtxt", b"@nsobid 00"), ("mod.json", br#"{"name":"Plain"}"#), ("thumb.png", b"p")]);
        let pv = inspect(&mods, &arc).unwrap();
        install(&mods, &pv.session, &[Pick { rel: String::new(), name: pv.candidates[0].name.clone() }]).unwrap();
        let mut seen: Vec<String> = fs::read_dir(mods.join("Plain")).unwrap().flatten().map(|e| e.file_name().to_string_lossy().into_owned()).collect();
        seen.sort();
        assert_eq!(seen, vec!["exefs", "mod.json", "romfs", "thumb.png"]);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn unsafe_and_empty_archives_are_refused() {
        let g = tmp("bad");
        let mods = g.join("mods");
        let arc = g.join("bad.zip");
        zip_of(&arc, &[("x/romfs/a:b", b"1")]);
        assert!(inspect(&mods, &arc).is_err());
        zip_of(&arc, &[("readme.txt", b"hello")]);
        assert!(matches!(inspect(&mods, &arc), Err(e) if e.contains("No mod found")));
        assert!(fs::read_dir(&mods).unwrap().flatten().next().is_none(), "no staging folder left");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_title_id_folder_takes_the_archive_name() {
        let g = tmp("tid");
        let mods = g.join("mods");
        let arc = g.join("Cool Mod.zip");
        zip_of(&arc, &[("atmosphere/contents/04007EF01F8AE000/romfs/x.bin", b"1"), ("atmosphere/contents/0100000000000000/romfs/y.bin", b"1")]);
        let pv = inspect(&mods, &arc).unwrap();
        assert_eq!(pv.candidates.len(), 1);
        assert_eq!(pv.candidates[0].name, "Cool Mod");
        cancel(&pv.session);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_numbered_or_off_installed_copy_is_replaced_in_place() {
        let g = tmp("inplace");
        let mods = g.join("mods");
        fs::create_dir_all(mods.join("03-Alpha/romfs")).unwrap();
        fs::create_dir_all(mods.join("_Beta/romfs")).unwrap();
        let arc = g.join("p.zip");
        zip_of(&arc, &[("Alpha/romfs/x.bin", b"1"), ("Beta/romfs/y.bin", b"1")]);
        let pv = inspect(&mods, &arc).unwrap();
        let names: Vec<_> = pv.candidates.iter().map(|c| (c.name.as_str(), c.exists)).collect();
        assert_eq!(names, vec![("03-Alpha", true), ("_Beta", true)]);
        cancel(&pv.session);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mod_left_half_replaced_gets_its_name_back() {
        let g = tmp("stale");
        let mods = g.join("mods");
        fs::create_dir_all(mods.join(".oc-install-old-1-2-Gamma/romfs")).unwrap();
        fs::create_dir_all(mods.join(".oc-install-new-1-3/romfs")).unwrap();
        let arc = g.join("e.zip");
        zip_of(&arc, &[("readme.txt", b"x")]);
        let _ = inspect(&mods, &arc);
        assert!(mods.join("Gamma/romfs").is_dir());
        assert!(!mods.join(".oc-install-new-1-3").exists());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn the_copy_is_capped_whatever_the_header_says() {
        let g = tmp("cap");
        let src = g.join("big");
        fs::write(&src, vec![0u8; 4096]).unwrap();
        let mut f = File::open(&src).unwrap();
        assert!(copy_capped(&mut f, &g.join("out"), 1000).is_err());
        let mut f = File::open(&src).unwrap();
        assert_eq!(copy_capped(&mut f, &g.join("out2"), 4096).unwrap(), 4096);
        let _ = fs::remove_dir_all(&g);
    }
}
