//! Damages in-memory copies of real packages and reads them (the package, then every asset in it) in a child process,
//! so a panic, an abort, a hang and running out of memory are all seen. Nothing is written to the game folder.
//!
//!     cargo run --release -p ue3 --example damage -- <CookedXenon> <cases per kind> [jobs]
//!
//! Kinds starting with `u-` damage the unpacked package (handed over as an uncompressed one), which reaches the table
//! and asset readers; the others damage the file as it is on disk. The child's address space is limited with
//! `prlimit` (Linux), so an unbounded allocation shows up as an abort.

use std::path::{Path, PathBuf};
use std::process::Command;
use ue3::package::{Package, Reader};

const KINDS: [&str; 13] =
    ["none", "zero4k", "zero1m", "junk4k", "head4k", "bit", "cut", "allzero", "u-bit", "u-junk64", "u-junk4k", "u-word", "u-tables"];

fn rng(s: &mut u64) -> usize {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    *s as usize
}

/// The file rewritten as an uncompressed package: the unpacked bytes, with the chunk count zeroed.
fn unpacked(path: &Path, raw: Vec<u8>) -> Vec<u8> {
    let mut r = Reader::new(&raw, 12);
    r.fstring().expect("folder");
    r.skip(4 * 8 + 16).expect("header");
    let gens = r.i32().expect("generations") as usize;
    r.skip(gens * 12 + 12).expect("header");
    let at = r.o;
    let mut data = Package::from_bytes(path.into(), "x".into(), raw).expect("an undamaged package").data;
    data[at..at + 4].fill(0);
    data
}

fn damage(d: &mut Vec<u8>, kind: &str, seed: u64) {
    let mut s = seed.wrapping_mul(0x9E3779B97F4A7C15) | 1;
    for _ in 0..4 {
        rng(&mut s);
    }
    let n = d.len();
    let block = |s: &mut u64, size: usize| {
        let at = (rng(s) % n.div_ceil(size)) * size;
        at..(at + size).min(n)
    };
    match kind {
        "none" => {}
        "zero4k" => d[block(&mut s, 4096)].fill(0),
        "zero1m" => d[block(&mut s, 1 << 20)].fill(0),
        "junk4k" | "u-junk4k" => d[block(&mut s, 4096)].iter_mut().for_each(|x| *x = rng(&mut s) as u8),
        "u-junk64" => {
            for _ in 0..1 + seed % 40 {
                d[block(&mut s, 64)].iter_mut().for_each(|x| *x = rng(&mut s) as u8);
            }
        }
        "head4k" => d[64.min(n)..4096.min(n)].iter_mut().for_each(|x| *x = rng(&mut s) as u8),
        "bit" => d[rng(&mut s) % n] ^= 1 << (rng(&mut s) % 8),
        "u-bit" => {
            for _ in 0..1 + seed % 500 {
                d[rng(&mut s) % n] ^= 1 << (rng(&mut s) % 8);
            }
        }
        "u-word" => {
            const V: [i32; 9] = [-1, 0, 1, 2, i32::MAX, i32::MIN, 0x0fff_ffff, 65_535, -2];
            for _ in 0..1 + seed % 200 {
                let at = rng(&mut s) % (n - 4);
                d[at..at + 4].copy_from_slice(&V[rng(&mut s) % V.len()].to_be_bytes());
            }
        }
        // The name, import and export tables sit at the front.
        "u-tables" => {
            for _ in 0..1 + seed % 30 {
                d[64 + rng(&mut s) % (n / 8).max(128).min(n - 64)] = rng(&mut s) as u8;
            }
        }
        "cut" => d.truncate(rng(&mut s) % n),
        "allzero" => d.fill(0),
        _ => panic!("kind {kind}"),
    }
}

/// Everything the renderer's loader can ask of a package.
fn read_assets(p: &Package, cooked: &Path) {
    let tfc = ue3::texture::TfcCache::new(cooked);
    let mut levels = false;
    for i in 1..=p.exports.len() as i32 {
        let _ = p.obj_path(i);
        match p.class_name(i) {
            "StaticMesh" => drop(ue3::mesh::read_static_mesh(p, i)),
            "SkeletalMesh" => {
                if let Ok(m) = ue3::skel::read_skeletal_mesh(p, i) {
                    let _ = m.inv_ref_bases();
                }
            }
            "Texture2D" | "LightMapTexture2D" | "ShadowMapTexture2D" => drop(ue3::texture::read_texture(p, i, &tfc)),
            "Material" | "MaterialInstanceConstant" | "MaterialBlended" | "DecalMaterial" | "MaterialInstanceTimeVarying" => {
                let name = p.obj_path(i);
                let find = |q: &str| (q == name).then_some((p, i)).or_else(|| (1..=p.exports.len() as i32).find(|&e| p.obj_path(e) == q).map(|e| (p, e)));
                let _ = ue3::matir::build_by(&name, find);
                let _ = ue3::pmaterial::export_json(p, i);
            }
            "StaticMeshComponent" | "SpeedTreeComponent" | "SpeedTree" => levels = true,
            c if c.starts_with("Particle") && c.ends_with("Emitter") => drop(ue3::particle::read_emitter(p, i)),
            _ => {}
        }
    }
    if levels {
        let _ = ue3::level::placements(p);
        let _ = ue3::level::component_lights(p);
        let _ = ue3::level::component_shadows(p).count();
        let _ = ue3::speedtree::tree_placements(p);
        let _ = ue3::speedtree::tree_assets(p);
    }
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    if a[1] == "one" {
        let path = PathBuf::from(&a[2]);
        let mut d = std::fs::read(&path).expect("read");
        if a[3].starts_with("u-") {
            d = unpacked(&path, d);
        }
        damage(&mut d, &a[3], a[4].parse().expect("seed"));
        let cooked = path.parent().expect("folder").to_path_buf();
        match Package::from_bytes(path, "x".into(), d) {
            Ok(p) => read_assets(&p, &cooked),
            Err(e) => {
                eprintln!("{e:#}");
                std::process::exit(3)
            }
        }
        return;
    }
    let mut files: Vec<PathBuf> = std::fs::read_dir(&a[1])
        .expect("folder")
        .flatten()
        .map(|e| e.path())
        .filter(|p| p.extension().is_some_and(|x| x == "xxx") && !p.to_string_lossy().contains("Audio"))
        .collect();
    files.sort();
    let reps: u64 = a[2].parse().expect("cases per kind");
    let jobs: usize = a.get(3).and_then(|j| j.parse().ok()).unwrap_or(6);
    let me = std::env::current_exe().expect("own path");
    let mut totals = std::collections::BTreeMap::<String, u32>::new();
    for kind in KINDS {
        let next = std::sync::atomic::AtomicU64::new(0);
        let tally = std::sync::Mutex::new(std::collections::BTreeMap::<String, (u32, String)>::new());
        std::thread::scope(|sc| {
            for _ in 0..jobs {
                sc.spawn(|| loop {
                    let i = next.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                    if i >= reps {
                        break;
                    }
                    let mut s = i * 7919 + 13;
                    rng(&mut s);
                    rng(&mut s);
                    let f = &files[rng(&mut s) % files.len()];
                    let o = Command::new("timeout")
                        .args(["-s", "KILL", "120", "prlimit", "--as=4294967296"])
                        .arg(&me)
                        .arg("one")
                        .arg(f)
                        .args([kind, &i.to_string()])
                        .output()
                        .expect("child");
                    use std::os::unix::process::ExitStatusExt;
                    let msg = String::from_utf8_lossy(&o.stderr).trim().replace('\n', " | ");
                    let r = match (o.status.code(), o.status.signal()) {
                        // A panic caught on the way (there is none here) still prints; count it from the text too.
                        _ if msg.contains("panicked at") => "PANIC",
                        (Some(0), _) => "read",
                        (Some(3), _) => "clean error",
                        (Some(124 | 137), _) | (_, Some(9)) => "HANG",
                        _ => "ABORT",
                    };
                    let at = msg.find("panicked at").unwrap_or(0);
                    let why: String = msg[at..].chars().take(200).collect();
                    let mut t = tally.lock().expect("tally");
                    let e = t.entry(r.into()).or_insert((0, format!("{} seed {i}: {why}", f.file_name().unwrap_or_default().to_string_lossy())));
                    e.0 += 1;
                });
            }
        });
        println!("== {kind}");
        for (k, (n, example)) in tally.into_inner().expect("tally") {
            println!("  {n:5} {k}   e.g. {example}");
            *totals.entry(k).or_default() += n;
        }
    }
    println!("total {totals:?}");
}
