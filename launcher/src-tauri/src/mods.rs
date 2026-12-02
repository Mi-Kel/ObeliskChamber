//! The launcher's Mods page: the installed mods as the game finds them, their parts, their RomFS clashes, and the changes a player
//! makes to them (switch a part on or off, change which mod wins, delete, open the folder).
//!
//! Ported in idea and layout from metrist38/fefw-recomp #272 and #286 (launcher mod manager, GPL-3, as this project), with our rules
//! in place of theirs, so the page always shows what the game will do:
//! - Mods are found as the runtime finds them (runtime/src/services/common.cpp find_mods, and Set up's fefw_build.py find_mod_dirs): a
//!   folder below mods/ (up to 4 levels) holding romfs/ or exefs/; a name starting with `-` or `_` is off, `.` is hidden; a 16-digit
//!   folder named after another title is skipped.
//! - A part is switched on or off in the mod's own mod.ini (`romfs = on|off`, `exefs = on|off`), as the game's Mods menu does
//!   (common.cpp mods_set). Folders are not renamed for that, so a pack stays the same for an emulator.
//! - When two mods have the same RomFS file, `[fs] mod_priority` decides (src/services/fs.cpp): `first` (the default, as Eden) uses the
//!   mod whose path sorts first by name bytes; `last` the one sorted last ignoring case. Names match ignoring ASCII case unless
//!   `[fs] mod_name_case = exact`.
//! - Changing which mod wins renames the top-level mod folders to `NN-name` (two digits and a hyphen), the order Eden also uses, so a
//!   pack reordered here wins the same way there. Only a prefix of exactly that shape is ever taken off a name.
//! Nothing here runs while the game or Set up is running: the game holds the mods' files open and reads mod.ini at its start.

use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::sync::{Mutex, MutexGuard};

use serde::Serialize;

const MAX_DEPTH: usize = 4;
const REORDER_TMP: &str = ".oc-reorder-";

/// One change to the mods folder at a time (two windows, a double click).
static WRITE: Mutex<()> = Mutex::new(());
pub fn write_lock() -> MutexGuard<'static, ()> {
    WRITE.lock().unwrap_or_else(|e| e.into_inner())
}

#[derive(Serialize, Clone, Default)]
pub struct ModEntry {
    /// The path below mods/ with `/` between folders: what the game logs and sorts by.
    pub folder: String,
    /// The mod's own name (mod.json "name"), else the folder's name without the launcher's `NN-` order prefix.
    pub name: String,
    pub version: Option<String>,
    pub author: Option<String>,
    pub description: Option<String>,
    /// thumb.png / thumb.jpg / thumb.webp next to romfs/, as a data: URL (at most 2 MiB).
    pub thumb: Option<String>,
    pub top_level: bool,
    /// Off by its name (`-` or `_` first), or by a parent folder's name: the game leaves the whole folder out.
    pub off_by_name: bool,
    /// Off by a parent folder's name only: switching the mod on here can't help (the parent has to be renamed).
    pub off_by_parent: bool,
    pub has_romfs: bool,
    pub has_exefs: bool,
    pub romfs_on: bool,
    pub exefs_on: bool,
    /// exefs/ patch files (.ips, .ips32, .pchtxt): Set up builds them into the game.
    pub patches: u32,
    /// exefs/ code mods (.dll), loaded when the game starts if [fs] dll_mods is on.
    pub dlls: u32,
    /// exefs/ .sites files (code hooks Set up lifts).
    pub sites: u32,
    pub romfs_files: u64,
    pub bytes: u64,
    /// Installed from the Browse tab (source.json): the GameBanana mod, its page, and the date of the version installed.
    pub gamebanana_id: Option<String>,
    pub page_url: Option<String>,
    pub source_updated: Option<u64>,
}

#[derive(Serialize, Clone)]
pub struct Clash {
    pub winner: String,
    pub loser: String,
    pub files: u32,
    /// Up to 20 of the paths, the game's spelling.
    pub examples: Vec<String>,
}

#[derive(Serialize)]
pub struct Snapshot {
    pub mods_dir: String,
    pub mods: Vec<ModEntry>,
    pub clashes: Vec<Clash>,
    /// `first` or `last` ([fs] mod_priority).
    pub priority: String,
    pub exact_case: bool,
    pub dll_mods: bool,
    /// `[mods] exefs_order` as Set up reads it: `eden` (name bytes) or `lower` (name ignoring case, the default).
    pub exefs_order: String,
    /// Folders left over from a reorder that did not finish, given their names back when the page was read.
    pub recovered: u32,
}

#[derive(Default, serde::Deserialize)]
struct Manifest {
    name: Option<String>,
    version: Option<String>,
    author: Option<String>,
    description: Option<String>,
}

fn leaf_off(folder: &str) -> bool {
    let leaf = folder.rsplit('/').next().unwrap_or(folder);
    leaf.starts_with('-') || leaf.starts_with('_')
}

fn is_hex_id(s: &str) -> bool {
    s.len() == 16 && s.bytes().all(|c| c.is_ascii_hexdigit())
}

/// The launcher's own order prefix: exactly two digits and a hyphen ("07-Name"). Anything else in a name is the author's.
pub fn strip_order_prefix(name: &str) -> &str {
    let b = name.as_bytes();
    if b.len() > 3 && b[0].is_ascii_digit() && b[1].is_ascii_digit() && b[2] == b'-' {
        &name[3..]
    } else {
        name
    }
}

/// A value from the game's ObeliskChamber.ini, read as the runtime reads it (src/diag/config.cpp: sections and keys ignore case, a
/// quoted value verbatim, `;`/`#` comments after whitespace). The environment (NXRT_<SECTION>_<KEY>) wins, as in the game.
pub fn game_setting(game_dir: &Path, section: &str, key: &str) -> Option<String> {
    // an empty variable counts as not set, as in the game
    if let Ok(v) = std::env::var(format!("NXRT_{}_{}", section.to_uppercase(), key.to_uppercase())) {
        if !v.is_empty() {
            return Some(v.trim().to_string());
        }
    }
    let text = fs::read(game_dir.join("ObeliskChamber.ini")).ok()?;
    let text = String::from_utf8_lossy(&text);
    let mut cur = String::new();
    let mut found = None;
    for raw in text.trim_start_matches('\u{feff}').lines() {
        let s = raw.trim();
        if s.is_empty() || s.starts_with(';') || s.starts_with('#') {
            continue;
        }
        if let Some(rest) = s.strip_prefix('[') {
            if let Some(end) = rest.find(']') {
                cur = rest[..end].trim().to_ascii_lowercase();
            }
            continue;
        }
        let Some(eq) = s.find('=') else { continue };
        if cur != section || s[..eq].trim().to_ascii_lowercase() != key {
            continue;
        }
        let rest = &s[eq + 1..];
        let r = rest.trim_start_matches([' ', '\t']);
        let v = if let Some(q) = r.strip_prefix('"') {
            q.find('"').map(|e| q[..e].to_string()).unwrap_or_else(|| q.trim().to_string())
        } else {
            let b = rest.as_bytes();
            let cut = (1..b.len()).find(|&i| (b[i] == b';' || b[i] == b'#') && (b[i - 1] == b' ' || b[i - 1] == b'\t')).unwrap_or(b.len());
            rest[..cut].trim().to_string()
        };
        found = Some(v);
    }
    found
}

/// mod.ini as the runtime reads it (common.cpp read_mod_state): a missing file or line means on.
fn read_state(dir: &Path) -> (bool, bool) {
    let (mut romfs, mut exefs) = (true, true);
    if let Ok(text) = fs::read_to_string(dir.join("mod.ini")) {
        for line in text.lines() {
            let line = line.split(['#', ';']).next().unwrap_or("");
            let Some((k, v)) = line.split_once('=') else { continue };
            let k: String = k.chars().filter(|c| !c.is_whitespace()).collect::<String>().to_ascii_lowercase();
            let v: String = v.chars().filter(|c| !c.is_whitespace()).collect::<String>().to_ascii_lowercase();
            let off = matches!(v.as_str(), "off" | "0" | "false" | "no");
            match k.as_str() {
                "romfs" => romfs = !off,
                "exefs" => exefs = !off,
                _ => {}
            }
        }
    }
    (romfs, exefs)
}

/// Writes mod.ini as the game's Mods menu does (common.cpp mods_set), through a temporary file so a crash leaves the old one.
fn write_state(dir: &Path, romfs: bool, exefs: bool) -> Result<(), String> {
    let text = format!(
        "# Written by the launcher's Mods page. on = this part of the mod is used, off = it is left out.\nromfs = {}\nexefs = {}\n",
        if romfs { "on" } else { "off" },
        if exefs { "on" } else { "off" }
    );
    let tmp = dir.join("mod.ini.tmp");
    fs::write(&tmp, text).map_err(|e| format!("Could not write mod.ini: {e}"))?;
    fs::rename(&tmp, dir.join("mod.ini")).map_err(|e| format!("Could not write mod.ini: {e}"))
}

fn lower_ext(p: &Path) -> String {
    p.extension().map(|e| e.to_string_lossy().to_ascii_lowercase()).unwrap_or_default()
}

/// Files and bytes below `dir`, and (when `romfs` is given) the RomFS paths relative to romfs/ with `/`.
fn walk(dir: &Path, rel: &str, out_files: &mut u64, out_bytes: &mut u64, romfs: Option<&mut Vec<String>>) {
    let mut stack = vec![(dir.to_path_buf(), rel.to_string())];
    let mut list = romfs;
    while let Some((d, r)) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_symlink() {
                continue;
            }
            let name = e.file_name().to_string_lossy().into_owned();
            let child = if r.is_empty() { name.clone() } else { format!("{r}/{name}") };
            if ft.is_dir() {
                stack.push((e.path(), child));
            } else if ft.is_file() {
                *out_files += 1;
                *out_bytes += e.metadata().map(|m| m.len()).unwrap_or(0);
                if let Some(l) = list.as_deref_mut() {
                    l.push(child);
                }
            }
        }
    }
}

fn exefs_counts(dir: &Path) -> (u32, u32, u32) {
    let (mut patches, mut dlls, mut sites) = (0, 0, 0);
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let p = e.path();
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_dir() {
                if !e.file_name().to_string_lossy().starts_with('.') {
                    stack.push(p);
                }
                continue;
            }
            match lower_ext(&p).as_str() {
                "ips" | "ips32" | "pchtxt" => patches += 1,
                "dll" => dlls += 1,
                "sites" => sites += 1,
                _ => {}
            }
        }
    }
    (patches, dlls, sites)
}

fn thumb_of(dir: &Path) -> Option<String> {
    for (ext, mime) in [("png", "image/png"), ("jpg", "image/jpeg"), ("jpeg", "image/jpeg"), ("webp", "image/webp")] {
        let p = dir.join(format!("thumb.{ext}"));
        let Ok(m) = fs::metadata(&p) else { continue };
        if !m.is_file() || m.len() > 2 * 1024 * 1024 {
            continue;
        }
        let bytes = fs::read(&p).ok()?;
        return Some(format!("data:{mime};base64,{}", base64(&bytes)));
    }
    None
}

fn base64(b: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut s = String::with_capacity((b.len() + 2) / 3 * 4);
    for c in b.chunks(3) {
        let n = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
        for i in 0..4 {
            if i <= c.len() {
                s.push(T[(n >> (18 - 6 * i) & 63) as usize] as char);
            } else {
                s.push('=');
            }
        }
    }
    s
}

struct Found {
    folder: String,
    dir: PathBuf,
    off_by_name: bool,
}

/// The mods below `root`, switched-off ones too, as common.cpp find_mods walks them.
fn discover(root: &Path) -> Vec<Found> {
    let mut out = Vec::new();
    fn rec(dir: &Path, name: &str, depth: usize, off: bool, out: &mut Vec<Found>) {
        if depth > 0 && (dir.join("romfs").is_dir() || dir.join("exefs").is_dir()) {
            out.push(Found { folder: name.to_string(), dir: dir.to_path_buf(), off_by_name: off });
            return;
        }
        if depth >= MAX_DEPTH {
            return;
        }
        let Ok(rd) = fs::read_dir(dir) else { return };
        // followed through links and junctions, as the runtime's is_directory does
        let mut subs: Vec<_> = rd.flatten().filter(|e| fs::metadata(e.path()).map(|m| m.is_dir()).unwrap_or(false)).collect();
        subs.sort_by_key(|e| e.file_name());
        for e in subs {
            let sub = e.file_name().to_string_lossy().into_owned();
            if sub.is_empty() || sub.starts_with('.') {
                continue;
            }
            if is_hex_id(&sub) && u64::from_str_radix(&sub, 16).ok() != Some(crate::setup::PROGRAM_ID) {
                continue;
            }
            let child = if name.is_empty() { sub.clone() } else { format!("{name}/{sub}") };
            rec(&e.path(), &child, depth + 1, off || sub.starts_with('-') || sub.starts_with('_'), out);
        }
    }
    rec(root, "", 0, false, &mut out);
    out
}

/// A folder left as `.oc-reorder-N-<name>` by a reorder that stopped half way gets its name back (or `<name> (2)` if taken).
fn recover_reorder(root: &Path) -> u32 {
    let mut n = 0;
    let Ok(rd) = fs::read_dir(root) else { return 0 };
    for e in rd.flatten() {
        let name = e.file_name().to_string_lossy().into_owned();
        let Some(rest) = name.strip_prefix(REORDER_TMP) else { continue };
        let Some((_, orig)) = rest.split_once('-') else { continue };
        let mut target = root.join(orig);
        let mut k = 2;
        while target.exists() {
            target = root.join(format!("{orig} ({k})"));
            k += 1;
        }
        if fs::rename(e.path(), &target).is_ok() {
            n += 1;
        }
    }
    n
}

/// What the Mods page shows.
pub fn list(game_dir: &Path) -> Snapshot {
    let root = game_dir.join("mods");
    let _g = write_lock();
    let recovered = recover_reorder(&root);
    // compared exactly, as fs.cpp does (anything but "last" is first)
    let priority = match game_setting(game_dir, "fs", "mod_priority") {
        Some(ref s) if s == "last" => "last",
        _ => "first",
    };
    let exact_case = game_setting(game_dir, "fs", "mod_name_case").map(|s| s.eq_ignore_ascii_case("exact")).unwrap_or(false);
    let exefs_order = if game_setting(game_dir, "mods", "exefs_order").is_some_and(|s| s.eq_ignore_ascii_case("eden")) { "eden" } else { "lower" };
    let dll_mods = game_setting(game_dir, "fs", "dll_mods").map(|s| !matches!(s.to_ascii_lowercase().as_str(), "0" | "false" | "off" | "no")).unwrap_or(true);
    let mut mods = Vec::new();
    let mut romfs_of: Vec<Vec<String>> = Vec::new();
    for f in discover(&root) {
        let manifest: Manifest = fs::read(f.dir.join("mod.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
        let (romfs_on, exefs_on) = read_state(&f.dir);
        let has_romfs = f.dir.join("romfs").is_dir();
        let has_exefs = f.dir.join("exefs").is_dir();
        let (patches, dlls, sites) = if has_exefs { exefs_counts(&f.dir.join("exefs")) } else { (0, 0, 0) };
        let (mut files, mut bytes) = (0u64, 0u64);
        let mut paths = Vec::new();
        if has_romfs {
            walk(&f.dir.join("romfs"), "", &mut files, &mut bytes, Some(&mut paths));
        }
        let romfs_files = files;
        if has_exefs {
            walk(&f.dir.join("exefs"), "", &mut files, &mut bytes, None);
        }
        let source: serde_json::Value = fs::read(f.dir.join("source.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
        let leaf = f.folder.rsplit('/').next().unwrap_or(&f.folder);
        let leaf = leaf.trim_start_matches(['-', '_']);
        let name = manifest.name.filter(|s| !s.trim().is_empty()).unwrap_or_else(|| strip_order_prefix(leaf).to_string());
        mods.push(ModEntry {
            top_level: !f.folder.contains('/'),
            name,
            version: manifest.version.filter(|s| !s.trim().is_empty()),
            author: manifest.author.filter(|s| !s.trim().is_empty()),
            description: manifest.description.filter(|s| !s.trim().is_empty()),
            thumb: thumb_of(&f.dir),
            off_by_parent: f.off_by_name && !leaf_off(&f.folder),
            off_by_name: f.off_by_name,
            has_romfs,
            has_exefs,
            romfs_on,
            exefs_on,
            patches,
            dlls,
            sites,
            romfs_files,
            bytes,
            gamebanana_id: source.get("gamebanana_id").and_then(|v| v.as_str()).map(String::from),
            page_url: source.get("page_url").and_then(|v| v.as_str()).filter(|u| u.starts_with("https://")).map(String::from),
            source_updated: source.get("updated_at").and_then(|v| v.as_u64()),
            folder: f.folder,
        });
        romfs_of.push(if has_romfs && romfs_on && !f.off_by_name { paths } else { Vec::new() });
    }
    // The game's order: by name bytes (first wins) or ignoring case (last wins), src/services/fs.cpp.
    let mut order: Vec<usize> = (0..mods.len()).collect();
    if priority == "first" {
        order.sort_by(|&a, &b| mods[a].folder.as_bytes().cmp(mods[b].folder.as_bytes()));
    } else {
        order.sort_by(|&a, &b| mods[b].folder.to_ascii_lowercase().cmp(&mods[a].folder.to_ascii_lowercase()));
    }
    // first owner of each path in that order wins
    let mut owner: HashMap<String, (usize, String)> = HashMap::new();
    let mut pairs: BTreeMap<(usize, usize), (u32, Vec<String>)> = BTreeMap::new();
    for &i in &order {
        for p in &romfs_of[i] {
            let key = if exact_case { p.clone() } else { p.to_ascii_lowercase() };
            match owner.get(&key) {
                Some((w, shown)) => {
                    let e = pairs.entry((*w, i)).or_default();
                    e.0 += 1;
                    if e.1.len() < 20 {
                        e.1.push(shown.clone());
                    }
                }
                None => {
                    owner.insert(key, (i, p.clone()));
                }
            }
        }
    }
    let clashes = pairs
        .into_iter()
        .map(|((w, l), (files, examples))| Clash { winner: mods[w].folder.clone(), loser: mods[l].folder.clone(), files, examples })
        .collect();
    // shown in the game's order: the mod that wins clashes first
    let mods = order.iter().map(|&i| mods[i].clone()).collect();
    Snapshot { mods_dir: root.to_string_lossy().into_owned(), mods, clashes, priority: priority.to_string(), exact_case, dll_mods, exefs_order: exefs_order.to_string(), recovered }
}

/// `folder` as a path inside mods/, refusing anything that could leave it.
fn resolve(game_dir: &Path, folder: &str) -> Result<PathBuf, String> {
    let root = game_dir.join("mods");
    let rel = Path::new(folder);
    if folder.is_empty() || rel.is_absolute() || !rel.components().all(|c| matches!(c, Component::Normal(_))) {
        return Err("That is not a mod folder.".into());
    }
    let p = root.join(rel);
    let (Ok(cr), Ok(cp)) = (root.canonicalize(), p.canonicalize()) else { return Err("That mod is not there any more.".into()) };
    if !cp.starts_with(&cr) || cp == cr {
        return Err("That is not a mod folder.".into());
    }
    if !(p.join("romfs").is_dir() || p.join("exefs").is_dir()) {
        return Err("That folder is not a mod (no romfs or exefs folder in it).".into());
    }
    Ok(p)
}

/// Switches a mod's parts in its mod.ini. A mod off by its name (`_name`) is given its name back when a part is switched on.
pub fn set_parts(game_dir: &Path, folder: &str, romfs: bool, exefs: bool) -> Result<String, String> {
    let _g = write_lock();
    let mut dir = resolve(game_dir, folder)?;
    if let Some((parent, _)) = folder.rsplit_once('/') {
        if parent.split('/').any(|p| p.starts_with('-') || p.starts_with('_')) {
            return Err(format!("This mod is off because its folder {parent} starts with - or _: rename that folder to switch it on."));
        }
    }
    let mut folder = folder.to_string();
    let leaf = dir.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    if (romfs || exefs) && (leaf.starts_with('_') || leaf.starts_with('-')) {
        let plain = leaf.trim_start_matches(['-', '_']);
        if plain.is_empty() {
            return Err("This mod's folder name is only - or _: rename it first.".into());
        }
        let target = dir.with_file_name(plain);
        if target.exists() {
            return Err(format!("There is already a folder named {plain}: rename one of them first."));
        }
        fs::rename(&dir, &target).map_err(|e| format!("Could not rename the mod's folder: {e}"))?;
        folder = match folder.rsplit_once('/') {
            Some((parent, _)) => format!("{parent}/{plain}"),
            None => plain.to_string(),
        };
        dir = target;
    }
    write_state(&dir, romfs, exefs)?;
    Ok(folder)
}

/// Makes the top-level mods win in the order given (first = wins clashes): each is renamed `NN-name`, numbered for the game's
/// [fs] mod_priority (with `first`, 01 wins; with `last`, the highest number). Two passes through temporary names, so a swap of two
/// names never collides; a pass that stops half way is undone at the next list(). Returns old folder -> new folder.
pub fn reorder(game_dir: &Path, wins_first: &[String]) -> Result<BTreeMap<String, String>, String> {
    let _g = write_lock();
    let root = game_dir.join("mods");
    let priority_last = game_setting(game_dir, "fs", "mod_priority").map(|s| s == "last").unwrap_or(false);
    let mut seen = std::collections::HashSet::new();
    for f in wins_first {
        if f.contains('/') || !seen.insert(f.clone()) {
            return Err("Only top-level mods can be reordered, each once.".into());
        }
        resolve(game_dir, f)?;
    }
    let n = wins_first.len();
    let width = 2usize;
    if n > 99 {
        return Err("More than 99 mods: reorder them by renaming their folders.".into());
    }
    let mut plan = Vec::new();
    for (i, f) in wins_first.iter().enumerate() {
        let off = f.starts_with('_') || f.starts_with('-');
        let stem = strip_order_prefix(f.trim_start_matches(['-', '_'])).to_string();
        let rank = if priority_last { n - i } else { i + 1 };
        let new = format!("{}{:0width$}-{stem}", if off { &f[..1] } else { "" }, rank);
        plan.push((f.clone(), new));
    }
    let mut map = BTreeMap::new();
    let changed: Vec<_> = plan.into_iter().filter(|(a, b)| a != b).collect();
    for (a, b) in &changed {
        if root.join(b).exists() && !changed.iter().any(|(x, _)| x == b) {
            return Err(format!("There is already a folder named {b}: rename it first."));
        }
        map.insert(a.clone(), b.clone());
    }
    let mut temps = Vec::new();
    for (k, (a, _)) in changed.iter().enumerate() {
        let tmp = root.join(format!("{REORDER_TMP}{k}-{a}"));
        if let Err(e) = fs::rename(root.join(a), &tmp) {
            for (orig, t) in temps.iter().rev() {
                let _ = fs::rename(t, root.join(orig));
            }
            return Err(format!("Could not rename {a}: {e}"));
        }
        temps.push((a.clone(), tmp));
    }
    for ((_, b), (_, tmp)) in changed.iter().zip(temps.iter()) {
        fs::rename(tmp, root.join(b)).map_err(|e| format!("Could not rename to {b}: {e}"))?;
    }
    Ok(map)
}

/// Deletes a mod's folder (asked first on the page).
pub fn delete(game_dir: &Path, folder: &str) -> Result<(), String> {
    let _g = write_lock();
    let dir = resolve(game_dir, folder)?;
    fs::remove_dir_all(&dir).map_err(|e| format!("Could not delete the mod: {e}"))
}

pub fn dir_of(game_dir: &Path, folder: &str) -> Result<PathBuf, String> {
    resolve(game_dir, folder)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mk(root: &Path, rel: &str, files: &[&str]) {
        for f in files {
            let p = root.join("mods").join(rel).join(f);
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b"x").unwrap();
        }
    }

    fn tmp() -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc-mods-test-{}-{:?}", std::process::id(), std::thread::current().id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    #[test]
    fn order_prefix_is_only_two_digits_and_a_hyphen() {
        assert_eq!(strip_order_prefix("07-Name"), "Name");
        assert_eq!(strip_order_prefix("2-in-1 Pack"), "2-in-1 Pack");
        assert_eq!(strip_order_prefix("2_player"), "2_player");
        assert_eq!(strip_order_prefix("100-x"), "100-x");
    }

    #[test]
    fn first_wins_by_name_bytes_and_mod_ini_parts() {
        let g = tmp();
        mk(&g, "B", &["romfs/Data/a.bin", "romfs/Data/b.bin"]);
        mk(&g, "a", &["romfs/data/A.bin", "exefs/x.pchtxt"]);
        mk(&g, "_off", &["romfs/Data/a.bin"]);
        let s = list(&g);
        assert_eq!(s.priority, "first");
        // "B" sorts before "a" by bytes: it wins and is listed first
        assert_eq!(s.mods.iter().map(|m| m.folder.as_str()).collect::<Vec<_>>(), vec!["B", "_off", "a"]);
        assert_eq!(s.clashes.len(), 1);
        assert_eq!((s.clashes[0].winner.as_str(), s.clashes[0].loser.as_str(), s.clashes[0].files), ("B", "a", 1));
        let a = s.mods.iter().find(|m| m.folder == "a").unwrap();
        assert_eq!((a.patches, a.romfs_files), (1, 1));
        // switching a's RomFS off in mod.ini ends the clash
        set_parts(&g, "a", false, true).unwrap();
        assert!(list(&g).clashes.is_empty());
        assert!(fs::read_to_string(g.join("mods/a/mod.ini")).unwrap().contains("romfs = off"));
        // switching on a mod that is off by name gives it its name back
        assert_eq!(set_parts(&g, "_off", true, true).unwrap(), "off");
        assert!(g.join("mods/off/romfs").is_dir());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn last_priority_ignores_case() {
        let g = tmp();
        fs::write(g.join("ObeliskChamber.ini"), "[FS]\nmod_priority = last ; as before 0.3.3\n").unwrap();
        mk(&g, "B", &["romfs/x.bin"]);
        mk(&g, "a", &["romfs/X.bin"]);
        let s = list(&g);
        assert_eq!(s.priority, "last");
        assert_eq!((s.clashes[0].winner.as_str(), s.clashes[0].loser.as_str()), ("B", "a"));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn exact_case_has_no_clash_between_cases() {
        let g = tmp();
        fs::write(g.join("ObeliskChamber.ini"), "[fs]\nmod_name_case = exact\n").unwrap();
        mk(&g, "A", &["romfs/x.bin"]);
        mk(&g, "B", &["romfs/X.bin"]);
        assert!(list(&g).clashes.is_empty());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn reorder_numbers_so_the_first_wins_and_keeps_names() {
        let g = tmp();
        mk(&g, "Zed", &["romfs/x.bin"]);
        mk(&g, "01-Alpha", &["romfs/x.bin"]);
        mk(&g, "2-in-1 Pack", &["romfs/x.bin"]);
        let map = reorder(&g, &["Zed".into(), "2-in-1 Pack".into(), "01-Alpha".into()]).unwrap();
        assert_eq!(map.get("Zed").map(String::as_str), Some("01-Zed"));
        assert_eq!(map.get("2-in-1 Pack").map(String::as_str), Some("02-2-in-1 Pack"));
        assert_eq!(map.get("01-Alpha").map(String::as_str), Some("03-Alpha"));
        let s = list(&g);
        assert_eq!(s.mods[0].folder, "01-Zed");
        assert!(s.clashes.iter().all(|c| c.winner == "01-Zed"));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_stopped_reorder_is_undone() {
        let g = tmp();
        mk(&g, ".oc-reorder-0-Mine", &["romfs/x.bin"]);
        let s = list(&g);
        assert_eq!(s.recovered, 1);
        assert_eq!(s.mods[0].folder, "Mine");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn paths_outside_mods_are_refused() {
        let g = tmp();
        mk(&g, "A", &["romfs/x.bin"]);
        assert!(resolve(&g, "../A").is_err());
        assert!(resolve(&g, "").is_err());
        assert!(resolve(&g, "A/romfs").is_err());
        assert!(resolve(&g, "A").is_ok());
        let _ = fs::remove_dir_all(&g);
    }
}
