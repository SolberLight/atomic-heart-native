//! Persistent ASLR-safe on-device relocatable JIT code cache (`<userdir>/jit_cache/`).
//!
//! Format: append-only binary log `<cache_dir>/cfjit-<version>-<arch>-<pe_sha16>.bin`, where
//! `<version>` is `cache_version()` in hex: each code generation variant has its own file, and
//! the newest file of one other variant is kept so two builds or switch settings can be
//! compared without rebuilding the cache every time.
//! Each record stores the unpatched relocatable machine code + `(offset, helper_id)` table.
//! On reload, `patch_relocs` fills in current-process helper addresses so cached code is
//! 100% ASLR-safe across restarts, and truncated tail records are safely ignored.

use crate::arena::{CodeTable, WxArena};
use crate::cpu::SeNtFn64;
use crate::lower::{patch_relocs, CompiledCode};
use crate::memory::HELPER_COUNT;
use std::collections::{HashMap, HashSet};
use std::fs::{self, File, OpenOptions};
use std::io::{BufReader, Read, Seek, SeekFrom, Write};
use std::os::unix::fs::FileExt;
use std::path::PathBuf;
use std::sync::{Mutex, RwLock};

const CACHE_MAGIC: &[u8; 8] = b"AHPORTJ1";
const RECORD_MAGIC: u32 = 0x5245_4331; // "REC1"

/// Cached code embeds the code-table geometry (inline call probes), whether it was built with
/// LSE atomics and the W64_JIT_INLINE_* switches, so all are part of the version (file name and
/// header). Bump the high byte when code generation changes in other ways.
/// 3: shared cold exit block, branch-chain call probes with cold slow paths.
/// 4: a unit spans all `.pdata` chunks of its function.
/// 5: dirty-register tracking (bit 19 = `W64_JIT_DIRTY`), `switch` jump tables inside the
///    unit (bit 20 = `W64_JIT_JUMP_TABLES`).
/// Records may carry `FLAG_PRE`, and `PROMOTE_MAGIC` records may follow; files of this version
/// without them read the same.
fn cache_version() -> u32 {
    (5u32 << 24)
        | ((crate::lower::dirty_regs_enabled() as u32) << 19)
        | ((crate::lower::jump_tables_enabled() as u32) << 20)
        | ((crate::lower::host_has_lse() as u32) << 16)
        | ((crate::lower::inline_calls_enabled() as u32) << 17)
        | ((crate::lower::inline_atomics_enabled() as u32) << 18)
        | crate::arena::CODE_TABLE_BITS
}

/// Delete cache files of other versions for this executable, except the most recently
/// modified one.
fn prune_other_versions(dir: &PathBuf, keep: &str, suffix: &str) {
    let Ok(rd) = fs::read_dir(dir) else { return };
    let mut others: Vec<(std::time::SystemTime, PathBuf)> = rd
        .filter_map(|e| e.ok())
        .filter(|e| {
            let n = e.file_name().to_string_lossy().into_owned();
            n.starts_with("cfjit-") && n.ends_with(suffix) && n != keep
        })
        .filter_map(|e| Some((e.metadata().ok()?.modified().ok()?, e.path())))
        .collect();
    others.sort();
    others.pop(); // newest other variant stays
    for (_, p) in others {
        if fs::remove_file(&p).is_ok() {
            eprintln!("[jit] removed old cache {}", p.display());
        }
    }
}

pub const FLAG_EH: u32 = 4;
/// Compiled ahead of use by the background precompiler (`lib.rs`), not because the game ran it.
/// Such records are only indexed at startup and loaded the first time the game calls them; a
/// `PROMOTE_MAGIC` record written then makes later sessions preload them like any other.
pub const FLAG_PRE: u32 = 8;
const PROMOTE_MAGIC: u32 = 0x314F_5250; // "PRO1": u64 VA follows

/// Where a record's payload is in the file.
#[derive(Clone, Copy)]
pub struct RecMeta {
    pub flags: u32,
    pub reloc_count: u32,
    pub code_len: u32,
    /// File offset of the reloc table; the code follows it.
    pub payload: u64,
}

pub struct DiskCache {
    path: PathBuf,
    /// The append handle and the file length (where the next record goes).
    writer: Mutex<Option<(File, u64)>>,
    /// Positional reads of indexed records (pread: no shared file position).
    reader: Option<File>,
    /// Precompiled records not loaded yet: VA -> payload.
    index: RwLock<HashMap<u64, RecMeta>>,
}

fn read_record(f: &File, m: &RecMeta) -> Option<(Vec<u8>, Vec<(u32, u16)>)> {
    let rc = m.reloc_count as usize;
    let mut rel_buf = vec![0u8; rc * 8];
    f.read_exact_at(&mut rel_buf, m.payload).ok()?;
    let mut code = vec![0u8; m.code_len as usize];
    f.read_exact_at(&mut code, m.payload + rc as u64 * 8).ok()?;
    let relocs = (0..rc)
        .map(|i| {
            let off = u32::from_le_bytes(rel_buf[i * 8..i * 8 + 4].try_into().unwrap());
            let id = u16::from_le_bytes(rel_buf[i * 8 + 4..i * 8 + 6].try_into().unwrap());
            (off, id)
        })
        .collect();
    Some((code, relocs))
}

impl DiskCache {
    /// Opens (or creates) the cache for this executable. Records of code the game has run are
    /// loaded into `arena`/`nt_table` now; precompiled ones it has not run yet are indexed.
    /// Returns the cache, the number loaded and the number indexed.
    pub fn open_and_load(
        cache_dir: &str,
        pe_sha16: &str,
        pe_size: u64,
        arena: &WxArena,
        nt_table: &CodeTable,
    ) -> (Option<Self>, usize, usize) {
        if cache_dir.is_empty() {
            return (None, 0, 0);
        }
        let dir = PathBuf::from(cache_dir);
        if fs::create_dir_all(&dir).is_err() {
            return (None, 0, 0);
        }
        let arch = if cfg!(target_arch = "aarch64") {
            "aarch64"
        } else if cfg!(target_arch = "x86_64") {
            "x86_64"
        } else {
            "other"
        };
        let suffix = format!("-{arch}-{pe_sha16}.bin");
        let name = format!("cfjit-{:08x}{suffix}", cache_version());
        prune_other_versions(&dir, &name, &suffix);
        let path = dir.join(&name);

        let mut loaded = 0usize;
        let mut valid_len = 0u64;
        let mut header_ok = false;
        let mut index: HashMap<u64, RecMeta> = HashMap::new();

        if let Ok(f) = File::open(&path) {
            // Pass 1: headers only (buffered, payloads skipped). A later record for the same VA
            // replaces an earlier one, except that a precompiled record never replaces one of code
            // the game ran.
            let mut metas: HashMap<u64, RecMeta> = HashMap::new();
            let mut promoted: HashSet<u64> = HashSet::new();
            let file_len = f.metadata().map(|m| m.len()).unwrap_or(0);
            let mut r = BufReader::with_capacity(1 << 20, &f);
            let mut hdr = [0u8; 24];
            if r.read_exact(&mut hdr).is_ok()
                && &hdr[0..8] == CACHE_MAGIC
                && u32::from_le_bytes(hdr[8..12].try_into().unwrap()) == cache_version()
                && u32::from_le_bytes(hdr[12..16].try_into().unwrap()) == HELPER_COUNT as u32
                && u64::from_le_bytes(hdr[16..24].try_into().unwrap()) == pe_size
            {
                header_ok = true;
                valid_len = 24;
                let mut magic = [0u8; 4];
                while r.read_exact(&mut magic).is_ok() {
                    match u32::from_le_bytes(magic) {
                        RECORD_MAGIC => {
                            let mut rh = [0u8; 20];
                            if r.read_exact(&mut rh).is_err() {
                                break;
                            }
                            let va = u64::from_le_bytes(rh[0..8].try_into().unwrap());
                            let flags = u32::from_le_bytes(rh[8..12].try_into().unwrap());
                            let code_len = u32::from_le_bytes(rh[12..16].try_into().unwrap());
                            let reloc_count = u32::from_le_bytes(rh[16..20].try_into().unwrap());
                            if code_len == 0 || code_len > 4 * 1024 * 1024 || reloc_count > 65536 {
                                break;
                            }
                            let payload = valid_len + 24;
                            let skip = reloc_count as u64 * 8 + code_len as u64;
                            if payload + skip > file_len {
                                break; // truncated tail record
                            }
                            if r.seek_relative(skip as i64).is_err() {
                                break;
                            }
                            let m = RecMeta { flags, reloc_count, code_len, payload };
                            let keep_old = metas
                                .get(&va)
                                .map(|o| o.flags & FLAG_PRE == 0 && flags & FLAG_PRE != 0)
                                .unwrap_or(false);
                            if !keep_old {
                                metas.insert(va, m);
                            }
                            valid_len = payload + skip;
                        }
                        PROMOTE_MAGIC => {
                            let mut v = [0u8; 8];
                            if r.read_exact(&mut v).is_err() {
                                break;
                            }
                            promoted.insert(u64::from_le_bytes(v));
                            valid_len += 12;
                        }
                        _ => break,
                    }
                }
                // Pass 2: load what the game has used, in file order (mostly sequential reads).
                let mut hot: Vec<(u64, RecMeta)> = Vec::with_capacity(metas.len());
                for (va, m) in metas {
                    if m.flags & FLAG_PRE == 0 || promoted.contains(&va) {
                        hot.push((va, m));
                    } else {
                        index.insert(va, m);
                    }
                }
                hot.sort_unstable_by_key(|&(_, m)| m.payload);
                for (va, m) in hot {
                    let Some((mut code, relocs)) = read_record(&f, &m) else { continue };
                    if patch_relocs(&mut code, &relocs).is_err() {
                        continue;
                    }
                    // Startup cache load is single-threaded: pack tightly into 4 MiB RX slabs.
                    let Ok(ptr) = arena.emit(&code) else {
                        break;
                    };
                    let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
                    nt_table.insert_tagged(va, func, (m.flags & FLAG_EH) != 0);
                    loaded += 1;
                }
            }
        }

        let writer = if header_ok {
            let mut f = OpenOptions::new().read(true).write(true).open(&path).ok();
            if let Some(ref mut file) = f {
                let _ = file.set_len(valid_len);
                let _ = file.seek(SeekFrom::End(0));
            }
            f.map(|f| (f, valid_len))
        } else {
            index.clear();
            let mut f = OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .open(&path)
                .ok();
            if let Some(ref mut file) = f {
                let mut hdr = [0u8; 24];
                hdr[0..8].copy_from_slice(CACHE_MAGIC);
                hdr[8..12].copy_from_slice(&cache_version().to_le_bytes());
                hdr[12..16].copy_from_slice(&(HELPER_COUNT as u32).to_le_bytes());
                hdr[16..24].copy_from_slice(&pe_size.to_le_bytes());
                if file.write_all(&hdr).is_err() {
                    f = None;
                }
            }
            valid_len = 24;
            f.map(|f| (f, 24))
        };
        let reader = File::open(&path).ok();
        let indexed = index.len();

        eprintln!(
            "[jit] cache path={} loaded={} indexed={} bytes={}",
            path.display(),
            loaded,
            indexed,
            valid_len
        );

        (
            Some(Self {
                path,
                writer: Mutex::new(writer),
                reader,
                index: RwLock::new(index),
            }),
            loaded,
            indexed,
        )
    }

    fn write(&self, buf: &[u8]) -> Option<u64> {
        let Ok(mut guard) = self.writer.lock() else {
            return None;
        };
        let (f, len) = guard.as_mut()?;
        let at = *len;
        if f.write_all(buf).is_err() {
            *guard = None;
            return None;
        }
        *len += buf.len() as u64;
        Some(at)
    }

    /// Appends a record; returns where its payload is.
    pub fn append(&self, va: u64, flags: u32, unpatched: &CompiledCode) -> Option<RecMeta> {
        let mut buf = Vec::with_capacity(24 + unpatched.relocs.len() * 8 + unpatched.bytes.len());
        buf.extend_from_slice(&RECORD_MAGIC.to_le_bytes());
        buf.extend_from_slice(&va.to_le_bytes());
        buf.extend_from_slice(&flags.to_le_bytes());
        buf.extend_from_slice(&(unpatched.bytes.len() as u32).to_le_bytes());
        buf.extend_from_slice(&(unpatched.relocs.len() as u32).to_le_bytes());
        for &(off, id) in &unpatched.relocs {
            buf.extend_from_slice(&off.to_le_bytes());
            buf.extend_from_slice(&id.to_le_bytes());
            buf.extend_from_slice(&0u16.to_le_bytes());
        }
        buf.extend_from_slice(&unpatched.bytes);
        let at = self.write(&buf)?;
        Some(RecMeta {
            flags,
            reloc_count: unpatched.relocs.len() as u32,
            code_len: unpatched.bytes.len() as u32,
            payload: at + 24,
        })
    }

    /// Precompiled code for `va` that is on disk but not loaded yet.
    pub fn indexed(&self, va: u64) -> Option<RecMeta> {
        self.index.read().ok()?.get(&va).copied()
    }

    pub fn index_insert(&self, va: u64, m: RecMeta) {
        if let Ok(mut ix) = self.index.write() {
            ix.insert(va, m);
        }
    }

    pub fn index_len(&self) -> usize {
        self.index.read().map(|ix| ix.len()).unwrap_or(0)
    }

    /// Reads an indexed record (unpatched code and its relocs) and drops it from the index.
    /// The game is about to run it, so it is marked to be preloaded from the next start on.
    pub fn take_indexed(&self, va: u64, m: &RecMeta) -> Option<(Vec<u8>, Vec<(u32, u16)>)> {
        let rec = read_record(self.reader.as_ref()?, m)?;
        if let Ok(mut ix) = self.index.write() {
            ix.remove(&va);
        }
        let mut buf = [0u8; 12];
        buf[0..4].copy_from_slice(&PROMOTE_MAGIC.to_le_bytes());
        buf[4..12].copy_from_slice(&va.to_le_bytes());
        let _ = self.write(&buf);
        Some(rec)
    }

    pub fn path(&self) -> &PathBuf {
        &self.path
    }
}
