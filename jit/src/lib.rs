//! Clean-room `libninahjit.so` entrypoint: on-device x86-64 -> ARM64/x86-64 Cranelift JIT
//! for multi-module Win64 PE images (zero copyrighted game bytes).

pub mod arena;
pub mod cache;
pub mod cpu;
pub mod decoder;
pub mod lower;
pub mod lower_ext;
pub mod memory;
pub mod sha256;

use crate::arena::{CodeTable, WxArena};
use crate::cache::{DiskCache, FLAG_EH, FLAG_PRE};
use crate::cpu::*;
use crate::decoder::MappedPe;
use core::ffi::{c_char, c_void, CStr};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Mutex, OnceLock, RwLock};

struct JitEngine {
    images: RwLock<Vec<MappedPe>>,
    nt_table: CodeTable,
    arena: WxArena,
    compile_lock: Mutex<()>,
    cache: RwLock<Option<DiskCache>>,
    compiled_count: AtomicU64,
    cache_loaded_count: AtomicU64,
    /// Precompiled functions loaded from disk the first time the game called them.
    disk_loads: AtomicU64,
    pre: Precompile,
}

/// Background precompiler state (`w64_jit_precompile_*`): every function start in the images'
/// `.pdata`, compiled into the disk cache by low-priority threads so the game finds new code there
/// instead of compiling it on the thread that needs it.
#[derive(Default)]
struct Precompile {
    list: OnceLock<Vec<u64>>,
    next: AtomicUsize,
    done: AtomicUsize,
    compiled: AtomicU64,
    failed: AtomicU64,
    stop: AtomicBool,
}

impl JitEngine {
    fn new() -> Self {
        let nt_table = CodeTable::new();
        // JIT code probes the table inline (HelperId::CodeTable); the slot array never moves.
        memory::CODE_TABLE_BASE.store(nt_table.slots_base(), Ordering::Release);
        Self {
            images: RwLock::new(Vec::new()),
            nt_table,
            arena: WxArena::new(),
            compile_lock: Mutex::new(()),
            cache: RwLock::new(None),
            compiled_count: AtomicU64::new(0),
            cache_loaded_count: AtomicU64::new(0),
            disk_loads: AtomicU64::new(0),
            pre: Precompile::default(),
        }
    }

    /// Decode and compile `target` without the compile lock: this is the slow part, and several
    /// threads (the game's and the precompiler's) may do it at once. Returns the unpatched code.
    fn compile_unlocked(&self, target: u64, quiet: bool) -> Option<(lower::CompiledCode, bool, usize)> {
        let (decoded, has_eh) = {
            let imgs = self.images.read().unwrap();
            let pe = imgs.iter().find(|p| p.contains_code(target))?;
            let has_eh = pe.is_eh_entry(target);
            match decoder::decode_function(pe, target, 0) {
                Ok(d) => (d, has_eh),
                Err(e) => {
                    if !quiet {
                        eprintln!("[jit] decode_err target=0x{target:x} err={e}");
                    }
                    return None;
                }
            }
        };
        match lower::compile_function(&decoded, 0, true) {
            Ok(c) => Some((c, has_eh, decoded.instructions.len())),
            Err(e) => {
                if !quiet {
                    eprintln!("[jit] compile_err target=0x{target:x} err={e}");
                }
                None
            }
        }
    }

    /// Patch, emit and publish code for `target` (the caller holds the compile lock and has
    /// checked the table).
    fn publish(&self, target: u64, mut code: Vec<u8>, relocs: &[(u32, u16)], has_eh: bool) -> Option<SeNtFn64> {
        if let Err(e) = lower::patch_relocs(&mut code, relocs) {
            eprintln!("[jit] reloc_err target=0x{target:x} err={e}");
            return None;
        }
        // Concurrent-safe W^X emit: never toggles PROT_EXEC off any page with live code.
        let ptr = match self.arena.emit_live(&code) {
            Ok(p) => p,
            Err(e) => {
                eprintln!("[jit] arena_err target=0x{target:x} err={e}");
                return None;
            }
        };
        let func: SeNtFn64 = unsafe { core::mem::transmute(ptr) };
        self.nt_table.insert_tagged(target, func, has_eh);
        Some(func)
    }

    #[inline(always)]
    pub(crate) fn nt_fast_lookup(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }
        self.find_or_compile(target)
    }

    fn find_or_compile(&self, target: u64) -> Option<(SeNtFn64, bool)> {
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit);
        }

        // Precompiled and on disk: a read and a patch instead of a compile.
        let indexed = self.cache.read().ok().and_then(|g| g.as_ref().and_then(|dc| dc.indexed(target)));
        if let Some(m) = indexed {
            let rec = self.cache.read().ok().and_then(|g| g.as_ref().and_then(|dc| dc.take_indexed(target, &m)));
            if let Some((code, relocs)) = rec {
                let _guard = self.compile_lock.lock().unwrap();
                if let Some(hit) = self.nt_table.get_tagged(target) {
                    return Some(hit);
                }
                let has_eh = m.flags & FLAG_EH != 0;
                if let Some(func) = self.publish(target, code, &relocs, has_eh) {
                    self.disk_loads.fetch_add(1, Ordering::Relaxed);
                    return Some((func, has_eh));
                }
            }
        }

        let (compiled, has_eh, insns) = self.compile_unlocked(target, false)?;

        let _guard = self.compile_lock.lock().unwrap();
        if let Some(hit) = self.nt_table.get_tagged(target) {
            return Some(hit); // another thread finished it first
        }

        // Persist unpatched template bytes + relocs to on-device cache before patching.
        if let Ok(cache_guard) = self.cache.read() {
            if let Some(ref dc) = *cache_guard {
                let flags = if has_eh { FLAG_EH } else { 0 };
                dc.append(target, flags, &compiled);
            }
        }

        let len = compiled.bytes.len();
        let func = self.publish(target, compiled.bytes, &compiled.relocs, has_eh)?;
        let n = self.compiled_count.fetch_add(1, Ordering::Relaxed) + 1;
        if n <= 8 || (n & (n - 1)) == 0 {
            eprintln!(
                "[jit] compiled count={n} target=0x{target:x} insns={} bytes={} eh={} dirty_fallbacks={}",
                insns,
                len,
                has_eh as u8,
                crate::lower::DIRTY_FALLBACKS.load(Ordering::Relaxed)
            );
        }
        Some((func, has_eh))
    }

    /// One precompiler thread: takes function starts from the shared list until it is used up.
    fn precompile_worker(&self) {
        let Some(list) = self.pre.list.get() else { return };
        loop {
            if self.pre.stop.load(Ordering::Relaxed) {
                return;
            }
            let i = self.pre.next.fetch_add(1, Ordering::Relaxed);
            let Some(&va) = list.get(i) else { return };
            let known = self.nt_table.get_tagged(va).is_some()
                || self.cache.read().ok().map_or(true, |g| g.as_ref().map_or(true, |dc| dc.indexed(va).is_some()));
            if !known {
                // Quiet: code the game never runs may not decode, and the game path logs real failures.
                match self.compile_unlocked(va, true) {
                    Some((compiled, has_eh, _)) => {
                        if let Ok(g) = self.cache.read() {
                            if let Some(ref dc) = *g {
                                let flags = FLAG_PRE | if has_eh { FLAG_EH } else { 0 };
                                if let Some(m) = dc.append(va, flags, &compiled) {
                                    // The game may have compiled it meanwhile; then it is in the table
                                    // and the index entry is never used.
                                    dc.index_insert(va, m);
                                }
                            }
                        }
                        self.pre.compiled.fetch_add(1, Ordering::Relaxed);
                    }
                    None => {
                        self.pre.failed.fetch_add(1, Ordering::Relaxed);
                    }
                }
            }
            self.pre.done.fetch_add(1, Ordering::Relaxed);
        }
    }
}

static ENGINE: OnceLock<JitEngine> = OnceLock::new();

fn engine() -> &'static JitEngine {
    ENGINE.get_or_init(JitEngine::new)
}

#[inline(always)]
pub(crate) fn nt_fast_lookup_global(entry: u64) -> Option<(SeNtFn64, bool)> {
    engine().nt_fast_lookup(entry)
}

// ============================================================================
// Clean-room C ABI (`runtime/src/w64_jit.h`)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn w64_jit_lookup_host_pc(host_pc: usize, off_out: *mut usize) -> u64 {
    if let Some(eng) = ENGINE.get() {
        let (va, off) = eng.nt_table.lookup_host_pc(host_pc);
        if !off_out.is_null() {
            *off_out = off;
        }
        return va;
    }
    0
}

/// Code table fill: slots in use, entries that overflowed into the locked fallback map, total slots.
#[no_mangle]
pub unsafe extern "C" fn w64_jit_table_stats(used: *mut u64, overflow: *mut u64, slots: *mut u64) {
    let (u, o, s) = match ENGINE.get() {
        Some(eng) => eng.nt_table.stats(),
        None => (0, 0, 0),
    };
    if !used.is_null() { *used = u; }
    if !overflow.is_null() { *overflow = o; }
    if !slots.is_null() { *slots = s; }
}

/// Profiler support: (native address, guest VA) pairs of all compiled functions, see
/// `CodeTable::snapshot`.
#[no_mangle]
pub unsafe extern "C" fn w64_jit_code_snapshot(out: *mut u64, cap: usize) -> usize {
    match ENGINE.get() {
        Some(eng) => eng.nt_table.snapshot(out, cap),
        None => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_set_eh_hook(eh_call_fn: *mut c_void) {
    memory::EH_CALL_HOOK.store(eh_call_fn, Ordering::Release);
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_init(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
    cache_dir: *const c_char,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    let pe_slice = core::slice::from_raw_parts(image_bytes, image_size);
    /* Hash the first executable (.text) section only so runtime IAT patching with
     * host ASLR data-import addresses never invalidates the persistent disk cache. */
    let mut hash_slice = pe_slice;
    if pe_slice.len() >= 0x40 {
        let pe_off = u32::from_le_bytes([pe_slice[0x3c], pe_slice[0x3d], pe_slice[0x3e], pe_slice[0x3f]]) as usize;
        if pe_off + 24 <= pe_slice.len() {
            let nsecs = u16::from_le_bytes([pe_slice[pe_off + 6], pe_slice[pe_off + 7]]) as usize;
            let opt_sz = u16::from_le_bytes([pe_slice[pe_off + 20], pe_slice[pe_off + 21]]) as usize;
            let sec_base = pe_off + 24 + opt_sz;
            for i in 0..nsecs {
                let so = sec_base + i * 40;
                if so + 40 > pe_slice.len() { break; }
                let ch = u32::from_le_bytes([pe_slice[so + 36], pe_slice[so + 37], pe_slice[so + 38], pe_slice[so + 39]]);
                if (ch & 0x2000_0000) != 0 {
                    let vs = u32::from_le_bytes([pe_slice[so + 8], pe_slice[so + 9], pe_slice[so + 10], pe_slice[so + 11]]) as usize;
                    let va = u32::from_le_bytes([pe_slice[so + 12], pe_slice[so + 13], pe_slice[so + 14], pe_slice[so + 15]]) as usize;
                    let end = va.saturating_add(vs).min(pe_slice.len());
                    if end > va {
                        hash_slice = &pe_slice[va..end];
                        break;
                    }
                }
            }
        }
    }
    let pe_sha16 = sha256::sha256_hex_prefix(hash_slice, 8);

    eng.nt_table.clear();
    let cache_dir_str = if !cache_dir.is_null() {
        CStr::from_ptr(cache_dir).to_str().unwrap_or("")
    } else {
        ""
    };
    let (dc, loaded, indexed) = DiskCache::open_and_load(
        cache_dir_str,
        &pe_sha16,
        image_size as u64,
        &eng.arena,
        &eng.nt_table,
    );
    eng.cache_loaded_count.store(loaded as u64, Ordering::Relaxed);
    *eng.cache.write().unwrap() = dc;

    eprintln!(
        "[jit] init base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={} cached={} precompiled_on_disk={} sha16={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len(),
        loaded,
        indexed,
        pe_sha16
    );
    let mut imgs = eng.images.write().unwrap();
    imgs.clear();
    imgs.push(pe);
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_add_image(
    image_base: u64,
    image_bytes: *const u8,
    image_size: usize,
) -> i32 {
    if image_bytes.is_null() || image_size == 0 {
        return -1;
    }
    let eng = engine();
    let pe = MappedPe::from_memory(image_base, image_bytes, image_size);
    eprintln!(
        "[jit] add_image base=0x{:x} size=0x{:x} code=0x{:x}..0x{:x} pdata={} eh={}",
        pe.base,
        pe.size,
        pe.code_lo,
        pe.code_hi,
        pe.pdata.len(),
        pe.eh_funcs.len()
    );
    eng.images.write().unwrap().push(pe);
    0
}

#[no_mangle]
pub unsafe extern "C" fn w64_jit_call(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    loop {
        let Some((func, has_eh)) = eng.nt_fast_lookup(target) else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        let rc = memory::invoke_jit(c, target, func, has_eh);
        if rc == SE_TAIL_PENDING && (*c).error == SE_OK {
            target = (*c).rip;
            continue;
        }
        return rc;
    }
}

/// Direct continuation entry (skips EH push since caller's landing pad is already active).
#[no_mangle]
pub unsafe extern "C" fn w64_jit_call_raw(c: *mut SeCpu, mut target: u64) -> i32 {
    if c.is_null() {
        return SE_TARGET;
    }
    let eng = engine();
    let Some((func, _)) = eng.nt_fast_lookup(target) else {
        (*c).rip = target;
        (*c).error = SE_TARGET;
        return SE_TARGET;
    };
    let mut rc = func(c);
    while rc == SE_TAIL_PENDING && (*c).error == SE_OK {
        target = (*c).rip;
        let Some((f2, eh2)) = eng.nt_fast_lookup(target) else {
            if let Some(disp) = (*c).dispatch {
                return disp(c, target);
            }
            (*c).rip = target;
            (*c).error = SE_TARGET;
            return SE_TARGET;
        };
        rc = memory::invoke_jit(c, target, f2, eh2);
    }
    rc
}

#[no_mangle]
pub extern "C" fn w64_jit_stats(compiled_out: *mut u64, cached_out: *mut u64) {
    let eng = engine();
    if !compiled_out.is_null() {
        unsafe { *compiled_out = eng.compiled_count.load(Ordering::Relaxed); }
    }
    if !cached_out.is_null() {
        unsafe { *cached_out = eng.cache_loaded_count.load(Ordering::Relaxed); }
    }
}

/// Builds the precompile list: the start of every function in every image's `.pdata` (chunks
/// count once, under their function), in address order. Returns its length; call once, after
/// the images are added and before starting workers.
#[no_mangle]
pub extern "C" fn w64_jit_precompile_prepare() -> u64 {
    let eng = engine();
    let list = eng.pre.list.get_or_init(|| {
        let imgs = eng.images.read().unwrap();
        let mut v: Vec<u64> = Vec::new();
        for pe in imgs.iter() {
            v.extend(pe.pdata_root.iter().copied());
        }
        v.sort_unstable();
        v.dedup();
        v
    });
    list.len() as u64
}

/// Runs one precompiler thread to completion (or until `w64_jit_precompile_stop`). The caller
/// owns the thread: name, priority and cores.
#[no_mangle]
pub extern "C" fn w64_jit_precompile_worker() {
    engine().precompile_worker();
}

#[no_mangle]
pub extern "C" fn w64_jit_precompile_stop() {
    engine().pre.stop.store(true, Ordering::Relaxed);
}

/// Precompiler progress: functions done (compiled, failed or already known) of total, newly
/// compiled, failed; plus precompiled functions still waiting on disk and the ones loaded from
/// disk so far this session.
#[no_mangle]
pub unsafe extern "C" fn w64_jit_precompile_stats(
    done: *mut u64,
    total: *mut u64,
    compiled: *mut u64,
    failed: *mut u64,
    on_disk: *mut u64,
    disk_loads: *mut u64,
) {
    let eng = engine();
    let t = eng.pre.list.get().map_or(0, |l| l.len()) as u64;
    if !done.is_null() { *done = (eng.pre.done.load(Ordering::Relaxed) as u64).min(t); }
    if !total.is_null() { *total = t; }
    if !compiled.is_null() { *compiled = eng.pre.compiled.load(Ordering::Relaxed); }
    if !failed.is_null() { *failed = eng.pre.failed.load(Ordering::Relaxed); }
    if !on_disk.is_null() {
        *on_disk = eng.cache.read().ok().and_then(|g| g.as_ref().map(|dc| dc.index_len() as u64)).unwrap_or(0);
    }
    if !disk_loads.is_null() { *disk_loads = eng.disk_loads.load(Ordering::Relaxed); }
}
