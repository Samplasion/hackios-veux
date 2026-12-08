//! ios18prep RAMDISK.apfs STAGE_DIR MANIFEST
//!
//! Stages the iOS 18 restore ramdisk for the launchd test: every directory and symlink, every
//! non-Mach-O file, and only the Mach-O files that launchd, dyld, xpcproxy and /bin/* load.
//! The pruning rules are those of Bergamota's tools/renegade/mkroot.py. Writes the owner/mode
//! manifest that tools/apfs/mkapfs.py reads, and STAGE_DIR/../machos.txt (what has to be rewritten).

use goblin::mach::{Mach, SingleArch};
use renegade::apfs::{Container, Kind};
use renegade::io::{FileAt, ReadAt};
use std::collections::{BTreeMap, BTreeSet};
use std::error::Error;
use std::fs;
use std::io::Write;
use std::os::unix::fs::{PermissionsExt, symlink};
use std::path::{Component, Path};

const DROP: &[&str] = &["usr/local/", "usr/standalone/", "System/Library/Filesystems/", "System/Library/LaunchDaemons/"];

struct Entry {
    kind: Kind,
    mode: u16,
    uid: u32,
    gid: u32,
    ino: u64,
    target: String,
}

fn is_macho(d: &[u8]) -> bool {
    d.len() > 4 && matches!(d[..4], [0xcf, 0xfa, 0xed, 0xfe] | [0xca, 0xfe, 0xba, 0xbe])
}

/// The path with every symlink on the way followed, inside the image.
fn resolve(tree: &BTreeMap<String, Entry>, path: &str) -> Option<String> {
    let mut parts: Vec<String> = path.trim_start_matches('/').split('/').map(str::to_owned).rev().collect();
    let mut done = String::new();
    let mut hops = 0;
    while let Some(p) = parts.pop() {
        match p.as_str() {
            "" | "." => continue,
            ".." => {
                done.truncate(done.rfind('/').unwrap_or(0));
                continue;
            }
            _ => {}
        }
        let next = if done.is_empty() { p } else { format!("{done}/{p}") };
        let e = tree.get(&next)?;
        if e.kind == Kind::Symlink {
            hops += 1;
            if hops > 32 {
                return None;
            }
            if e.target.starts_with('/') {
                done.clear();
            }
            parts.extend(e.target.split('/').map(str::to_owned).rev());
        } else {
            done = next;
        }
    }
    Some(done)
}

fn dylibs(d: &[u8]) -> Result<Vec<String>, Box<dyn Error>> {
    let m = match Mach::parse(d)? {
        Mach::Binary(m) => m,
        Mach::Fat(f) => {
            let mut all = Vec::new();
            for i in 0..f.narches {
                if let SingleArch::MachO(m) = f.get(i)? {
                    all.extend(m.libs.iter().skip(1).map(|s| s.to_string()));
                }
            }
            return Ok(all);
        }
    };
    // libs[0] is goblin's "self"
    Ok(m.libs.iter().skip(1).map(|s| s.to_string()).collect())
}

fn main() -> Result<(), Box<dyn Error>> {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let [img, stage, manifest] = &a[..] else { return Err("usage: ios18prep IMAGE STAGE MANIFEST".into()) };
    let stage = Path::new(stage);
    if stage.exists() {
        return Err("STAGE exists".into());
    }
    let c = Container::open(FileAt::open(img)?)?;
    let v = c.volume(0)?;
    let mut tree = BTreeMap::new();
    v.walk(&mut |n| {
        if !n.path.is_empty() {
            // names come from the image: never let one leave the stage directory
            assert!(Path::new(n.path).components().all(|c| matches!(c, Component::Normal(_))), "bad path {}", n.path);
            tree.insert(n.path.to_owned(), Entry { kind: n.kind, mode: n.mode, uid: n.uid, gid: n.gid, ino: n.ino, target: n.target.unwrap_or("").to_owned() });
        }
        Ok(())
    })?;
    let read = |ino: u64| -> Result<Vec<u8>, Box<dyn Error>> {
        let f = v.open_file(ino)?;
        Ok(f.read_vec(0, f.size() as usize)?)
    };

    let mut todo: Vec<String> = ["sbin/launchd", "usr/lib/dyld", "usr/libexec/xpcproxy"].map(String::from).into();
    todo.extend(tree.keys().filter(|p| p.starts_with("bin/")).cloned());
    let (mut keep, mut missing) = (BTreeSet::new(), BTreeSet::new());
    while let Some(p) = todo.pop() {
        let Some(r) = resolve(&tree, &p) else {
            missing.insert(p);
            continue;
        };
        if keep.insert(r.clone()) {
            todo.extend(dylibs(&read(tree[&r].ino)?)?);
        }
    }

    fs::create_dir_all(stage)?;
    let mut man = fs::File::create(manifest)?;
    let mut list = fs::File::create(stage.parent().unwrap().join("machos.txt"))?;
    let mut pruned = 0;
    // BTreeMap order puts a directory before what is in it
    for (path, e) in &tree {
        if DROP.iter().any(|d| path.starts_with(d)) {
            continue;
        }
        let out = stage.join(path);
        // a symlinked parent would take the write outside the stage
        let mut up = out.parent();
        while let Some(u) = up.filter(|u| *u != stage) {
            assert!(!u.is_symlink(), "symlink parent of {path}");
            up = u.parent();
        }
        let ifmt = match e.kind {
            Kind::Dir => {
                fs::create_dir_all(&out)?;
                0o040000
            }
            Kind::Symlink => {
                symlink(&e.target, &out)?;
                0o120000
            }
            Kind::File => {
                let d = read(e.ino)?;
                if is_macho(&d) {
                    if !keep.contains(path) {
                        pruned += 1;
                        continue;
                    }
                    writeln!(list, "{path}")?;
                }
                fs::write(&out, &d)?;
                fs::set_permissions(&out, fs::Permissions::from_mode(u32::from(e.mode) | 0o600))?;
                0o100000
            }
            Kind::Other(_) => continue,
        };
        if e.kind == Kind::Symlink {
            writeln!(man, "{:o} {} {} {} {}", ifmt | e.mode, e.uid, e.gid, path, e.target)?;
        } else {
            writeln!(man, "{:o} {} {} {}", ifmt | e.mode, e.uid, e.gid, path)?;
        }
    }
    println!("{} entries, {} Mach-O kept, {pruned} pruned", tree.len(), keep.len());
    for m in missing {
        println!("not in the image: {m}");
    }
    Ok(())
}
