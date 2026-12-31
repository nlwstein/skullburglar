//! UE3 cooked package reader for 50 Cent: Blood on the Sand (Xenon, v538 / licensee 73).
//!
//! Big-endian, LZO-compressed chunks. The whole body is decompressed into memory at its
//! logical offsets, so export serial offsets index straight into `data`.

use anyhow::{Context, Result, bail, ensure};
use std::collections::HashMap;
use std::path::{Path, PathBuf};

pub const PACKAGE_TAG: u32 = 0x9E2A83C1;

// What a package may claim before it is called damaged, so a bad count or offset can't ask for gigabytes or loop.
// The disc's largest values are in brackets.
/// Uncompressed size [47 MB], also as a multiple of the file's size [4.25], plus a fixed allowance for tiny files.
const MAX_DATA: usize = 512 << 20;
const MAX_RATIO: usize = 16;
const RATIO_ALLOWANCE: usize = 16 << 20;
/// LZO can't expand much past 255 to 1 [33].
const MAX_CHUNK_RATIO: usize = 256;
/// Characters in one name [83]; the engine's own limit is 1024.
const MAX_NAME: usize = 1024;
/// Length of an object's outer chain [9].
const MAX_DEPTH: usize = 64;
/// Smallest encodings of one name, import and export: a count can't exceed the bytes left divided by these.
const MIN_NAME: usize = 12;
const MIN_IMPORT: usize = 28;
const MIN_EXPORT: usize = 72;

/// Big-endian cursor over a byte slice.
#[derive(Clone)]
pub struct Reader<'a> {
    pub d: &'a [u8],
    pub o: usize,
}

impl<'a> Reader<'a> {
    pub fn new(d: &'a [u8], o: usize) -> Self {
        Self { d, o }
    }
    pub fn remaining(&self) -> usize {
        self.d.len().saturating_sub(self.o)
    }
    pub fn bytes(&mut self, n: usize) -> Result<&'a [u8]> {
        let d: &'a [u8] = self.d;
        let Some(s) = self.o.checked_add(n).and_then(|end| d.get(self.o..end)) else {
            bail!("read past end ({} + {} > {})", self.o, n, d.len());
        };
        self.o += n;
        Ok(s)
    }
    pub fn u8(&mut self) -> Result<u8> {
        Ok(self.bytes(1)?[0])
    }
    pub fn u16(&mut self) -> Result<u16> {
        Ok(u16::from_be_bytes(self.bytes(2)?.try_into()?))
    }
    pub fn u32(&mut self) -> Result<u32> {
        Ok(u32::from_be_bytes(self.bytes(4)?.try_into()?))
    }
    pub fn i32(&mut self) -> Result<i32> {
        Ok(i32::from_be_bytes(self.bytes(4)?.try_into()?))
    }
    pub fn u64(&mut self) -> Result<u64> {
        Ok(u64::from_be_bytes(self.bytes(8)?.try_into()?))
    }
    pub fn f32(&mut self) -> Result<f32> {
        Ok(f32::from_be_bytes(self.bytes(4)?.try_into()?))
    }
    pub fn vec3(&mut self) -> Result<[f32; 3]> {
        Ok([self.f32()?, self.f32()?, self.f32()?])
    }
    pub fn skip(&mut self, n: usize) -> Result<()> {
        self.bytes(n).map(|_| ())
    }
    /// UE3 FString: i32 length (negative = UTF-16), includes the terminator.
    pub fn fstring(&mut self) -> Result<String> {
        let n = self.i32()?;
        if n == 0 {
            return Ok(String::new());
        }
        if n > 0 {
            let b = self.bytes(n as usize)?;
            Ok(String::from_utf8_lossy(&b[..b.len() - 1]).into_owned())
        } else {
            let n = n.unsigned_abs() as usize;
            let mut v: Vec<u16> = self.bytes(n.saturating_mul(2))?.chunks_exact(2).map(|c| u16::from_be_bytes([c[0], c[1]])).collect();
            v.pop();
            Ok(String::from_utf16_lossy(&v))
        }
    }
    /// Count-prefixed array of fixed-size elements ("TArray"); returns (count, slice).
    pub fn tarray_raw(&mut self, elem: usize) -> Result<(usize, &'a [u8])> {
        let n = self.i32()?;
        ensure!(n >= 0 && (n as usize) < 64 << 20, "bad array count {n}");
        let n = n as usize;
        Ok((n, self.bytes(n * elem)?))
    }
    /// UE3 BulkSerialize: i32 element size, then TArray.
    pub fn bulk_array(&mut self) -> Result<(usize, usize, &'a [u8])> {
        let es = self.i32()?;
        ensure!((0..4096).contains(&es), "bad bulk element size {es}");
        let (n, s) = self.tarray_raw(es as usize)?;
        Ok((es as usize, n, s))
    }
}

#[derive(Debug, Clone)]
pub struct Import {
    pub class_package: String,
    pub class_name: String,
    pub outer: i32,
    pub name: String,
}

#[derive(Debug, Clone)]
pub struct Export {
    pub class: i32,
    pub super_: i32,
    pub outer: i32,
    pub name: String,
    pub archetype: i32,
    pub flags: u64,
    pub serial_size: usize,
    pub serial_offset: usize,
    pub export_flags: u32,
}

pub struct Package {
    pub path: PathBuf,
    pub name: String,
    pub version: u16,
    pub licensee: u16,
    pub data: Vec<u8>,
    pub names: Vec<String>,
    pub imports: Vec<Import>,
    pub exports: Vec<Export>,
}

fn name_str(names: &[String], idx: i32, num: i32) -> String {
    let base = names.get(idx as usize).cloned().unwrap_or_else(|| format!("<name {idx}>"));
    if num > 0 { format!("{base}_{}", num - 1) } else { base }
}

impl Package {
    pub fn open(path: &Path) -> Result<Self> {
        let raw = std::fs::read(path).with_context(|| format!("read {}", path.display()))?;
        let name = path.file_stem().unwrap_or_default().to_string_lossy().into_owned();
        Self::from_bytes(path.to_path_buf(), name, raw)
    }

    pub fn from_bytes(path: PathBuf, name: String, raw: Vec<u8>) -> Result<Self> {
        let mut r = Reader::new(&raw, 0);
        ensure!(r.u32()? == PACKAGE_TAG, "{}: not a UE3 package", path.display());
        let ver = r.u32()?;
        let (version, licensee) = ((ver & 0xffff) as u16, (ver >> 16) as u16);
        let _header_size = r.i32()?;
        let _folder = r.fstring()?;
        let _pkg_flags = r.u32()?;
        let name_count = r.i32()? as usize;
        let name_off = r.i32()? as usize;
        let export_count = r.i32()? as usize;
        let export_off = r.i32()? as usize;
        let import_count = r.i32()? as usize;
        let import_off = r.i32()? as usize;
        let _depends_off = r.i32()?;
        r.skip(16)?; // guid
        let gens = r.i32()? as usize;
        r.skip(gens.saturating_mul(12))?;
        let _engine = r.i32()?;
        let _cooker = r.i32()?;
        let cflags = r.u32()?;
        let nchunks = r.i32()? as usize;
        ensure!(nchunks <= r.remaining() / 16, "bad chunk count {nchunks}");
        let mut chunks = Vec::with_capacity(nchunks);
        for _ in 0..nchunks {
            chunks.push((r.i32()? as usize, r.i32()? as usize, r.i32()? as usize, r.i32()? as usize));
        }
        let data = if chunks.is_empty() {
            raw
        } else {
            unpack(&raw, cflags, &chunks)?
        };

        let count_fits = |what: &str, count: usize, off: usize, min: usize| -> Result<()> {
            let room = data.len().saturating_sub(off) / min;
            ensure!(count <= room, "bad {what} count {count} at {off:#x} (room for {room})");
            Ok(())
        };
        count_fits("name", name_count, name_off, MIN_NAME)?;
        count_fits("import", import_count, import_off, MIN_IMPORT)?;
        count_fits("export", export_count, export_off, MIN_EXPORT)?;

        let mut r = Reader::new(&data, name_off);
        let mut names = Vec::with_capacity(name_count);
        for _ in 0..name_count {
            let n = r.fstring()?;
            ensure!(n.len() <= MAX_NAME, "a name of {} bytes", n.len());
            names.push(n);
            r.u64()?;
        }
        let mut r = Reader::new(&data, import_off);
        let mut imports = Vec::with_capacity(import_count);
        for _ in 0..import_count {
            let cp = (r.i32()?, r.i32()?);
            let cn = (r.i32()?, r.i32()?);
            let outer = r.i32()?;
            let n = (r.i32()?, r.i32()?);
            imports.push(Import {
                class_package: name_str(&names, cp.0, cp.1),
                class_name: name_str(&names, cn.0, cn.1),
                outer,
                name: name_str(&names, n.0, n.1),
            });
        }
        let mut r = Reader::new(&data, export_off);
        let mut exports = Vec::with_capacity(export_count);
        for _ in 0..export_count {
            let class = r.i32()?;
            let super_ = r.i32()?;
            let outer = r.i32()?;
            let n = (r.i32()?, r.i32()?);
            let archetype = r.i32()?;
            let flags = r.u64()?;
            let serial_size = r.i32()? as usize;
            let serial_offset = r.i32()? as usize;
            let ncomp = r.i32()? as usize;
            r.skip(ncomp.saturating_mul(12))?;
            let export_flags = r.u32()?;
            let nnet = r.i32()? as usize;
            r.skip(nnet.saturating_mul(4))?;
            r.skip(16 + 4)?;
            exports.push(Export {
                class,
                super_,
                outer,
                name: name_str(&names, n.0, n.1),
                archetype,
                flags,
                serial_size,
                serial_offset,
                export_flags,
            });
        }
        check_objects(data.len(), &imports, &exports)?;
        Ok(Self { path, name, version, licensee, data, names, imports, exports })
    }

    pub fn name(&self, idx: i32, num: i32) -> String {
        name_str(&self.names, idx, num)
    }

    /// The export at a package index; `None` for 0, an import or an index past the table.
    pub fn export(&self, idx: i32) -> Option<&Export> {
        self.exports.get(usize::try_from(idx).ok()?.checked_sub(1)?)
    }

    fn import(&self, idx: i32) -> Option<&Import> {
        if idx >= 0 {
            return None;
        }
        self.imports.get(idx.unsigned_abs() as usize - 1)
    }

    /// Object name of a package index (0 or an index past the tables = None).
    pub fn obj_name(&self, idx: i32) -> &str {
        self.export(idx).map(|e| e.name.as_str()).or_else(|| self.import(idx).map(|i| i.name.as_str())).unwrap_or("None")
    }

    pub fn outer_of(&self, idx: i32) -> i32 {
        self.export(idx).map(|e| e.outer).or_else(|| self.import(idx).map(|i| i.outer)).unwrap_or(0)
    }

    /// Dotted path *without* the package for exports (outer chain), e.g. `Env.Meshes.Wall01`.
    /// For imports the top outer is the source package name.
    pub fn obj_path(&self, idx: i32) -> String {
        let mut parts = vec![self.obj_name(idx).to_string()];
        let mut o = self.outer_of(idx);
        let mut guard = 0;
        while o != 0 && guard < MAX_DEPTH {
            parts.push(self.obj_name(o).to_string());
            o = self.outer_of(o);
            guard += 1;
        }
        parts.reverse();
        parts.join(".")
    }

    pub fn class_name(&self, idx: i32) -> &str {
        match (self.export(idx), self.import(idx)) {
            (Some(e), _) if e.class == 0 => "Class",
            (Some(e), _) => self.obj_name(e.class),
            (_, Some(i)) => &i.class_name,
            _ => "None",
        }
    }

    /// The serialized bytes of an export; empty when `idx` is not one.
    pub fn export_data(&self, idx: i32) -> &[u8] {
        self.export(idx)
            .and_then(|e| self.data.get(e.serial_offset..e.serial_offset.checked_add(e.serial_size)?))
            .unwrap_or_default()
    }

    /// Exports whose class is `class`.
    pub fn exports_of_class<'s>(&'s self, class: &'s str) -> impl Iterator<Item = i32> + 's {
        (1..=self.exports.len() as i32).filter(move |&i| self.class_name(i) == class)
    }

    pub fn class_histogram(&self) -> Vec<(String, usize)> {
        let mut h: HashMap<String, usize> = HashMap::new();
        for i in 1..=self.exports.len() as i32 {
            *h.entry(self.class_name(i).to_string()).or_default() += 1;
        }
        let mut v: Vec<_> = h.into_iter().collect();
        v.sort_by(|a, b| b.1.cmp(&a.1));
        v
    }
}

/// Object references stay inside the tables, outer chains end, and export data lies inside the package.
fn check_objects(data_len: usize, imports: &[Import], exports: &[Export]) -> Result<()> {
    let (ni, ne) = (imports.len() as i64, exports.len() as i64);
    let known = |i: i32| (-ni..=ne).contains(&(i as i64));
    for (i, e) in exports.iter().enumerate() {
        ensure!(known(e.class) && known(e.outer), "export {i} refers to an object that isn't there");
        ensure!(
            e.serial_size == 0 || e.serial_offset.checked_add(e.serial_size).is_some_and(|end| end <= data_len),
            "export {i} ({}) lies outside the package",
            e.name
        );
    }
    ensure!(imports.iter().all(|i| known(i.outer)), "an import refers to an object that isn't there");
    let outer = |i: i32| {
        if i > 0 { exports[i as usize - 1].outer } else { imports[i.unsigned_abs() as usize - 1].outer }
    };
    for first in (-(ni as i32)..=ne as i32).filter(|&i| i != 0) {
        let (mut at, mut depth) = (first, 0);
        while at != 0 {
            ensure!(depth < MAX_DEPTH, "object {first}'s outer chain doesn't end");
            at = outer(at);
            depth += 1;
        }
    }
    Ok(())
}

/// The package as it is once every chunk is decompressed at its own offset.
/// Chunks are (uncompressed offset, uncompressed size, compressed offset, compressed size).
fn unpack(raw: &[u8], cflags: u32, chunks: &[(usize, usize, usize, usize)]) -> Result<Vec<u8>> {
    ensure!(cflags == 2, "unsupported compression flags {cflags}");
    let limit = raw.len().saturating_mul(MAX_RATIO).saturating_add(RATIO_ALLOWANCE).min(MAX_DATA);
    let first = chunks.first().map_or(0, |c| c.0);
    ensure!(first <= raw.len(), "first chunk at {first:#x}, past the end of the file");
    let mut end = first;
    for &(uoff, usz, coff, csz) in chunks {
        ensure!(uoff >= end, "chunks overlap at {uoff:#x}");
        ensure!(coff.checked_add(csz).is_some_and(|e| e <= raw.len()), "chunk at {coff:#x} runs past the end of the file");
        ensure!(usz <= csz.saturating_mul(MAX_CHUNK_RATIO), "chunk at {coff:#x} claims {usz} bytes from {csz}");
        end = uoff.checked_add(usz).filter(|&e| e <= limit).with_context(|| format!("unpacked size over {limit} bytes"))?;
    }
    let mut out = vec![0u8; end];
    out[..first].copy_from_slice(&raw[..first]);
    for &(uoff, usz, coff, _) in chunks {
        decompress_chunk(raw, coff, &mut out[uoff..uoff + usz]).with_context(|| format!("chunk at {coff:#x}"))?;
    }
    Ok(out)
}

/// One LZO compressed chunk: tag, block size, compressed total, uncompressed total, block table, blocks.
pub fn decompress_chunk(raw: &[u8], off: usize, out: &mut [u8]) -> Result<()> {
    let mut r = Reader::new(raw, off);
    ensure!(r.u32()? == PACKAGE_TAG, "bad chunk tag");
    let _block = r.u32()?;
    let _ctotal = r.i32()?;
    let total = r.i32()? as usize;
    ensure!(total == out.len(), "chunk size {total} != {}", out.len());
    let mut blocks = Vec::new();
    let mut got = 0;
    while got < total {
        let (c, u) = (r.i32()? as usize, r.i32()? as usize);
        ensure!(u > 0 && u <= total - got, "bad lzo block size {u}");
        blocks.push((c, u));
        got += u;
    }
    let mut pos = 0;
    for (c, u) in blocks {
        crate::lzo::decompress(r.bytes(c)?, &mut out[pos..pos + u])?;
        pos += u;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn be(out: &mut Vec<u8>, v: i32) {
        out.extend_from_slice(&v.to_be_bytes());
    }

    fn string(out: &mut Vec<u8>, s: &str) {
        be(out, s.len() as i32 + 1);
        out.extend_from_slice(s.as_bytes());
        out.push(0);
    }

    /// A made-up package: names, one import (`Core.Package`), a package export holding a mesh export, and the mesh's
    /// data. With `chunked`, everything after the header is one LZO chunk, as in the cooked files.
    fn sample(chunked: bool) -> Vec<u8> {
        let header = |nchunks: i32, offs: [i32; 3]| {
            let mut h = Vec::new();
            h.extend_from_slice(&PACKAGE_TAG.to_be_bytes());
            be(&mut h, (73 << 16) | 538);
            be(&mut h, 0);
            string(&mut h, "None");
            be(&mut h, 0);
            for (count, off) in [(4, offs[0]), (2, offs[1]), (1, offs[2])] {
                be(&mut h, count);
                be(&mut h, off);
            }
            be(&mut h, 0);
            h.extend_from_slice(&[0; 16]);
            be(&mut h, 1);
            h.extend_from_slice(&[0; 12]);
            be(&mut h, 0);
            be(&mut h, 0);
            be(&mut h, if nchunks > 0 { 2 } else { 0 });
            be(&mut h, nchunks);
            h
        };
        let head_len = header(0, [0; 3]).len() as i32;
        let mut names = Vec::new();
        for n in ["None", "Core", "Package", "StaticMesh"] {
            string(&mut names, n);
            names.extend_from_slice(&[0; 8]);
        }
        let mut imports = Vec::new();
        for v in [1, 0, 2, 0, 0, 2, 0] {
            be(&mut imports, v);
        }
        let export = |class: i32, outer: i32, name: i32, size: i32, off: i32| {
            let mut e = Vec::new();
            for v in [class, 0, outer, name, 0, 0, 0, 0, size, off, 0, 0, 0] {
                be(&mut e, v);
            }
            e.extend_from_slice(&[0; 20]);
            e
        };
        let body_len = (names.len() + imports.len() + 2 * MIN_EXPORT + 64) as i32;
        // The body starts after the header, and after the one chunk entry when chunked.
        let start = head_len + if chunked { 16 } else { 0 };
        let offs = [start, start + (names.len() + imports.len()) as i32, start + names.len() as i32];
        let data_at = start + body_len - 64;
        let mut body = names.clone();
        body.extend_from_slice(&imports);
        body.extend(export(-1, 0, 2, 0, 0));
        body.extend(export(0, 1, 3, 64, data_at));
        body.extend((0..64u8).collect::<Vec<_>>());
        assert_eq!(body.len() as i32, body_len);

        let mut p = header(chunked as i32, offs);
        if !chunked {
            p.extend(body);
            return p;
        }
        let packed = lzokay_native::compress(&body).unwrap();
        let mut chunk = Vec::new();
        chunk.extend_from_slice(&PACKAGE_TAG.to_be_bytes());
        be(&mut chunk, 0x20000);
        be(&mut chunk, packed.len() as i32);
        be(&mut chunk, body.len() as i32);
        be(&mut chunk, packed.len() as i32);
        be(&mut chunk, body.len() as i32);
        chunk.extend(packed);
        for v in [start, body_len, start, chunk.len() as i32] {
            be(&mut p, v);
        }
        p.extend(chunk);
        p
    }

    fn parse(raw: Vec<u8>) -> Result<Package> {
        Package::from_bytes("made-up.xxx".into(), "made-up".into(), raw)
    }

    /// What the index and the asset readers ask of a package.
    fn walk(p: &Package) {
        for i in -3..=4 {
            let _ = (p.obj_path(i), p.class_name(i), p.export_data(i), crate::props::object_props(p, i).map(|_| ()));
        }
    }

    #[test]
    fn the_made_up_package_reads() {
        for chunked in [false, true] {
            let p = parse(sample(chunked)).unwrap_or_else(|e| panic!("chunked {chunked}: {e:#}"));
            assert_eq!(p.obj_path(2), "Package.StaticMesh");
            assert_eq!(p.class_name(1), "Package");
            assert_eq!(p.export_data(2).len(), 64);
        }
    }

    #[test]
    fn damaged_packages_never_panic() {
        let mut s = 0x1234_5678_9abc_def1u64;
        let mut r = move || {
            s ^= s << 13;
            s ^= s >> 7;
            s ^= s << 17;
            s as usize
        };
        for chunked in [false, true] {
            let good = sample(chunked);
            // Every word replaced by the values that break counts, offsets and sizes; then random bytes and cuts.
            for at in 0..good.len() - 4 {
                for v in [-1i32, 0, 1, 2, 3, 0x7fff_ffff, i32::MIN, 0x1000_0000, 0x0fff_ffff, -2, 5, 70_000] {
                    let mut d = good.clone();
                    d[at..at + 4].copy_from_slice(&v.to_be_bytes());
                    if let Ok(p) = parse(d) {
                        walk(&p);
                    }
                }
            }
            for case in 0..20_000 {
                let mut d = good.clone();
                for _ in 0..1 + case % 6 {
                    let at = r() % d.len();
                    d[at] = r() as u8;
                }
                if case % 5 == 0 {
                    d.truncate(r() % d.len());
                }
                if let Ok(p) = parse(d) {
                    walk(&p);
                }
            }
        }
    }

    /// Outer chains that loop would make the index walk them for ever.
    #[test]
    fn a_looping_outer_chain_is_refused() {
        let mut d = sample(false);
        let at = d.len() - 64 - 2 * MIN_EXPORT + 8; // the first export's outer
        d[at..at + 4].copy_from_slice(&2i32.to_be_bytes());
        let e = parse(d).err().expect("refused");
        assert!(format!("{e:#}").contains("outer chain"), "{e:#}");
    }
}
