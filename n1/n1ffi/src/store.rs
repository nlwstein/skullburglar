//! W2: the thread-safe store of shader modules and pipelines, and the workers that fill it.
//!
//! Before W2 the render thread compiled every shader (naga) and pipeline the moment a draw needed one, a few per
//! frame, and skipped the draws that had to wait. Now:
//! - **Everything that takes time runs on worker threads.** The render thread only looks things up (`pipe_lookup`) and,
//!   when something is missing, asks for it (`want_*`) and draws a fallback this frame.
//! - **Pipeline keys are small.** Cull mode and front face are dynamic state (Vulkan 1.3 core), so a scene pipeline is
//!   (shader, blend state, skinned). Two-sided and mirrored draws share a pipeline with their one-sided twins.
//! - **SPIR-V is cached on disk** by the hash of the WGSL it came from, and **the driver's `VkPipelineCache` is
//!   persisted**, so a warm start neither runs naga nor asks the driver to recompile anything it has seen.
//! - The startup step (`precompile.rs`) enumerates every shader and pipeline the disc can ask for and builds them here
//!   before the first level; whatever still turns up missing in play is counted (`late_*`) and logged.

use crate::log::{self, n1log};
use crate::shaders;
use anyhow::{Result, anyhow};
use ash::vk;
use matdef::codegen::Compiled;
use matdef::shader::ShaderFlags;
use std::collections::{HashMap, VecDeque};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering::Relaxed};
use std::sync::{Arc, Condvar, Mutex, OnceLock};

use crate::vkr::ao::AmbientOcclusion;
pub use crate::vkr::{DEPTH_FORMAT, HDR_FORMAT};
/// The SPIR-V cache folder. A same-frame A/B run (`ab.rs`) compiles different WGSL under the same material keys, so its
/// cache is a folder of its own and never mixes with a normal run's.
fn spv_dir() -> String {
    if crate::ab::enabled() { format!("spv-{SPV_REV}-ab") } else { format!("spv-{SPV_REV}") }
}

/// Bump when anything that changes SPIR-V without changing the WGSL text (naga upgrade, writer options) changes.
const SPV_REV: &str = "naga30-r1";
pub const NO_SHADER: u32 = u32::MAX;
pub const DISTORTION_FORMAT: vk::Format = vk::Format::R8G8B8A8_UNORM;

/// The one rule for `SceneKey::depth_read_only`, shared by the render thread, the live workers, the level preload and
/// the startup step (they each used to spell it out: a copy that drifted would be a pipeline built in play).
pub fn scene_depth_read_only(soft: bool, blend: u8) -> bool {
    soft && blend < 2
}

/// A scene pipeline: cull mode and front face are dynamic where the device allows, so two-sided and mirrored draws
/// share it.
#[derive(Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord, Debug)]
pub struct SceneKey {
    pub shader: u32,
    /// `vkr::blend_of`: 0 opaque, 1 masked, 2 alpha, 3 additive, 4 modulate.
    pub blend: u8,
    /// Opaque and masked material whose shader samples the read-only depth attachment.
    pub depth_read_only: bool,
    pub skin: bool,
    pub distortion: bool,
    /// The godray mask prepass uses the scene material's cutout shader. Some (true) writes sky.
    pub god_mask: Option<bool>,
    pub velocity: bool,
    /// Static cull state when the device can't switch it per draw: bit 0 two-sided, bit 1 mirrored. Always 0 with
    /// dynamic cull state.
    pub cull: u8,
    /// Fragment entry `fs` (with the cached static light code, for instances whose masked lights reach them) instead of
    /// `fs_nomask` (every other draw).
    pub masks: bool,
}

/// A particle pipeline: sprite or mesh module, its blend, and the vertex layout (variant 0 sprite, 1 velocity, 2 mesh).
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub struct PartKey {
    pub module: u32,
    pub blend: u8,
    pub two_sided: bool,
    pub variant: u8,
    pub distortion: bool,
}

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
enum AnyKey {
    Scene(SceneKey),
    Part(PartKey),
}

#[derive(Clone, Copy)]
enum PState {
    Building,
    Ready(vk::Pipeline),
    Failed,
}

#[derive(Clone, Copy)]
enum MState {
    Building,
    Ready(u32),
    Failed,
}

pub struct ModEntry {
    pub module: vk::ShaderModule,
    pub ntex: usize,
    /// How to find it again: scene modules by shader identity (`skey`), particle modules by the hash of their words.
    pub key: u64,
    /// The SPIR-V's name in the disk cache: the hash of the WGSL (scene) or of the words (particles).
    pub spv: u64,
    pub particle: bool,
    distortion: bool,
    /// B-332: the SPIR-V, kept only on `shaders::split_entries` GPUs to make one module per stage from.
    pub words: Option<Arc<Vec<u32>>>,
}

/// Who asked: the startup step or the render thread in play.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Origin {
    Startup,
    Live,
}

#[derive(Default)]
struct Inner {
    layouts: HashMap<usize, (vk::DescriptorSetLayout, vk::PipelineLayout)>,
    velocity_layouts: HashMap<usize, vk::PipelineLayout>,
    mods: Vec<ModEntry>,
    by_key: HashMap<u64, MState>,
    pipes: HashMap<AnyKey, PState>,
}

/// Counters for the report: everything is cumulative since the store was made.
#[derive(Default)]
pub struct Counters {
    pub shaders_startup: AtomicU32,
    pub shaders_live: AtomicU32,
    pub pipes_startup: AtomicU32,
    pub pipes_live: AtomicU32,
    /// Live requests made after the startup step ended: the ones the precompile missed.
    pub late_shaders: AtomicU32,
    pub late_pipes: AtomicU32,
    pub failed: AtomicU32,
    pub spv_hits: AtomicU32,
    pub spv_misses: AtomicU32,
    pub naga_us: AtomicU64,
    pub pipe_us: AtomicU64,
    pub pipe_max_us: AtomicU64,
    pub saved_pipes: AtomicU32,
}

pub type Task = Box<dyn FnOnce(&Arc<Store>) + Send>;

#[derive(Default)]
struct Queue {
    urgent: VecDeque<Task>,
    normal: VecDeque<Task>,
    stop: bool,
    running: usize,
}

pub struct Store {
    pub device: ash::Device,
    pub cache: vk::PipelineCache,
    /// B-248 (b): `vkMergePipelineCaches` needs `cache` externally synchronized, but the compile workers may now run
    /// while the persisted cache loads. Every pipeline creation with `cache` holds this for reading (creation is
    /// internally synchronized, so they stay parallel); the merge holds it for writing, a few ms.
    pub cache_use: std::sync::RwLock<()>,
    set0_layout: vk::DescriptorSetLayout,
    lm_layout: vk::DescriptorSetLayout,
    particle_layout: vk::PipelineLayout,
    inner: Mutex<Inner>,
    queue: Mutex<Queue>,
    wake: Condvar,
    /// Where workers above `max_active` wait (B-248): off `wake`, so a `notify_one` is never spent on a parked worker.
    park: Condvar,
    /// B-248: only workers with an index below this take tasks. The startup step may use more workers while the
    /// game is held; `set_max_active` lowers it to the play-time count when the step ends.
    max_active: std::sync::atomic::AtomicUsize,
    idle: Condvar,
    threads: Mutex<Vec<std::thread::JoinHandle<()>>>,
    pub ctr: Counters,
    /// Set when the startup step is over: live builds after this are misses.
    pub startup_done: AtomicBool,
    dir: Option<PathBuf>,
    cache_dirty_at: AtomicU32,
    ao: OnceLock<Option<AmbientOcclusion>>,
    /// Log every miss (`BOTS_N1_COMPILE_LOG=1`).
    pub log_misses: bool,
    /// Cull mode and front face are set per draw (Vulkan 1.3 dynamic state); else they are part of the pipeline key.
    pub dyn_cull: bool,
    samples: vk::SampleCountFlags,
    sgssaa: bool,
    /// For `precompile::maybe_save`.
    pub manifest_header: Mutex<String>,
    pub manifest_saved: AtomicU32,
    pub last_save: Mutex<std::time::Instant>,
    /// B-223: guards `cache` against the threads that outlive the renderer. The startup thread is never joined: when
    /// the host remakes the renderer (hybrid dual mode does, twice, at startup) it can still be merging the persisted
    /// cache into `cache`, or saving it, after `destroy` ran. Every merge into and every save of `cache` happens under
    /// this lock and only while the store is alive, and `destroy` takes it before destroying `cache`.
    gate: Mutex<Gate>,
    /// `shutdown` ran: the startup thread stops at its next step and starts no workers.
    stopping: AtomicBool,
}

#[derive(Default)]
struct Gate {
    /// `destroy` ran: `cache` is gone.
    dead: bool,
    /// The persisted cache has been merged into `cache` (or there was none to merge). Until then a save would replace
    /// the file with a nearly empty cache (B-223: each dual-mode remake cut it to 0.2 MB).
    loaded: bool,
}

fn distortion_blend() -> vk::PipelineColorBlendAttachmentState {
    vk::PipelineColorBlendAttachmentState::default()
        .blend_enable(true)
        .src_color_blend_factor(vk::BlendFactor::ONE)
        .dst_color_blend_factor(vk::BlendFactor::ONE)
        .src_alpha_blend_factor(vk::BlendFactor::ONE)
        .dst_alpha_blend_factor(vk::BlendFactor::ONE)
        .color_write_mask(vk::ColorComponentFlags::RGBA)
}

fn blend_state(blend_id: u8) -> Option<vk::PipelineColorBlendAttachmentState> {
    let over = |c: vk::PipelineColorBlendAttachmentState| {
        c.blend_enable(true)
            .src_alpha_blend_factor(vk::BlendFactor::ONE)
            .dst_alpha_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
            .alpha_blend_op(vk::BlendOp::ADD)
            .color_blend_op(vk::BlendOp::ADD)
            .color_write_mask(vk::ColorComponentFlags::RGBA)
    };
    let base = vk::PipelineColorBlendAttachmentState::default();
    match blend_id {
        2 => Some(over(
            base.src_color_blend_factor(vk::BlendFactor::SRC_ALPHA)
                .dst_color_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA),
        )),
        3 => Some(over(
            base.src_color_blend_factor(vk::BlendFactor::SRC_ALPHA).dst_color_blend_factor(vk::BlendFactor::ONE),
        )),
        4 => Some(over(
            base.src_color_blend_factor(vk::BlendFactor::DST_COLOR).dst_color_blend_factor(vk::BlendFactor::ZERO),
        )),
        _ => None,
    }
}

fn fnv(b: &[u8]) -> u64 {
    crate::plan::fnv(b)
}

impl Store {
    /// `dir`: the n1 cache directory (SPIR-V under `spv-*`, the pipeline cache as `pipeline_cache.bin`); `None` keeps
    /// everything in memory. `particle_layout` is the particle pipeline layout (made by the renderer).
    pub(crate) fn new(
        device: ash::Device,
        set0_layout: vk::DescriptorSetLayout,
        lm_layout: vk::DescriptorSetLayout,
        particle_layout: vk::PipelineLayout,
        dir: Option<PathBuf>,
        dyn_cull: bool,
        samples: vk::SampleCountFlags,
        sgssaa: bool,
    ) -> Result<Arc<Store>> {
        // Empty now; the persisted data is merged in by `load_persisted_cache` on the startup thread, because some
        // drivers (MoltenVK recompiles every cached shader library) take seconds to read it.
        let cache = unsafe { device.create_pipeline_cache(&vk::PipelineCacheCreateInfo::default(), None)? };
        if let Some(d) = &dir {
            let _ = std::fs::create_dir_all(d.join(spv_dir()));
        }
        Ok(Arc::new(Store {
            device,
            cache,
            cache_use: std::sync::RwLock::new(()),
            set0_layout,
            lm_layout,
            particle_layout,
            inner: Mutex::new(Inner::default()),
            queue: Mutex::new(Queue::default()),
            wake: Condvar::new(),
            park: Condvar::new(),
            max_active: std::sync::atomic::AtomicUsize::new(usize::MAX),
            idle: Condvar::new(),
            threads: Mutex::new(Vec::new()),
            ctr: Counters::default(),
            startup_done: AtomicBool::new(false),
            dir,
            cache_dirty_at: AtomicU32::new(0),
            ao: OnceLock::new(),
            log_misses: std::env::var("BOTS_N1_COMPILE_LOG").is_ok(),
            dyn_cull,
            samples,
            sgssaa,
            manifest_header: Mutex::new(String::new()),
            manifest_saved: AtomicU32::new(0),
            last_save: Mutex::new(std::time::Instant::now()),
            gate: Mutex::new(Gate::default()),
            stopping: AtomicBool::new(false),
        }))
    }

    /// Reads the driver's pipeline cache saved by an earlier run and merges it into the live one. Slow on some
    /// drivers: call from a background thread. Returns (bytes, seconds).
    ///
    /// `vkMergePipelineCaches` needs its destination externally synchronized: the merge holds `cache_use` for writing, so
    /// no pipeline is being created with `cache` during it (the compile workers may already run, B-248 (b)), and
    /// `gate`, so a `destroy` from a renderer remake can't free `cache` under it (B-223).
    pub fn load_persisted_cache(&self) -> (usize, f64) {
        let t = std::time::Instant::now();
        let mark_loaded = || self.gate.lock().unwrap_or_else(|p| p.into_inner()).loaded = true;
        let Some(d) = &self.dir else {
            mark_loaded();
            return (0, 0.0);
        };
        if std::env::var("BOTS_N1_PIPELINE_CACHE").map(|v| v == "0").unwrap_or(false) {
            mark_loaded();
            return (0, 0.0);
        }
        let Ok(data) = std::fs::read(d.join("pipeline_cache.bin")) else {
            mark_loaded();
            return (0, 0.0);
        };
        if self.stopping() {
            return (0, 0.0);
        }
        unsafe {
            // Reading the data is the slow part on some drivers; it makes a cache of its own, so it needs no lock.
            match self.device.create_pipeline_cache(&vk::PipelineCacheCreateInfo::default().initial_data(&data), None) {
                Ok(c) => {
                    {
                        let mut g = self.gate.lock().unwrap_or_else(|p| p.into_inner());
                        let _w = self.cache_use.write().unwrap_or_else(|p| p.into_inner());
                        if !g.dead {
                            let _ = self.device.merge_pipeline_caches(self.cache, &[c]);
                            g.loaded = true;
                        }
                    }
                    self.device.destroy_pipeline_cache(c, None);
                }
                Err(e) => {
                    n1log!(log::WARN, "summary: n1: pipeline cache not loaded: {e}");
                    mark_loaded();
                }
            }
        }
        (data.len(), t.elapsed().as_secs_f64())
    }

    /// `shutdown` ran (the renderer is going away): the startup step gives up.
    pub fn stopping(&self) -> bool {
        self.stopping.load(Relaxed)
    }

    pub fn start_workers(self: &Arc<Self>, n: usize) {
        let mut t = self.threads.lock().unwrap();
        // After `shutdown` (a remake while the startup step ran) no workers: `shutdown` has already joined its own.
        if self.stopping() {
            return;
        }
        for k in t.len()..n {
            let s = self.clone();
            t.push(
                std::thread::Builder::new()
                    .name(format!("n1-compile-{k}"))
                    .spawn(move || s.worker(k))
                    .expect("spawn n1 compile worker"),
            );
        }
    }

    /// B-248: workers with an index at or above `n` stop taking tasks (they finish the one they run).
    pub fn set_max_active(&self, n: usize) {
        let _q = self.queue.lock().unwrap();
        self.max_active.store(n, Relaxed);
        self.wake.notify_all();
    }

    fn worker(self: Arc<Self>, k: usize) {
        loop {
            let task = {
                let mut q = self.queue.lock().unwrap();
                loop {
                    if q.stop {
                        return;
                    }
                    if k >= self.max_active.load(Relaxed) {
                        q = self
                            .park
                            .wait_timeout(q, std::time::Duration::from_millis(250))
                            .unwrap()
                            .0;
                        continue;
                    }
                    if let Some(t) = q.urgent.pop_front().or_else(|| q.normal.pop_front()) {
                        q.running += 1;
                        break t;
                    }
                    q = self.wake.wait(q).unwrap();
                }
            };
            let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                scenekit::test_panic("compile");
                task(&self)
            }));
            if r.is_err() {
                self.ctr.failed.fetch_add(1, Relaxed);
                n1log!(log::WARN, "n1ffi: compile worker task panicked");
            }
            let mut q = self.queue.lock().unwrap();
            q.running -= 1;
            if q.running == 0 && q.urgent.is_empty() && q.normal.is_empty() {
                self.idle.notify_all();
            }
        }
    }

    pub fn spawn(&self, urgent: bool, t: Task) {
        let mut q = self.queue.lock().unwrap();
        if urgent {
            q.urgent.push_back(t);
        } else {
            q.normal.push_back(t);
        }
        self.wake.notify_one();
    }

    /// Nothing queued and no worker busy.
    pub fn is_idle(&self) -> bool {
        let q = self.queue.lock().unwrap_or_else(|p| p.into_inner());
        q.running == 0 && q.urgent.is_empty() && q.normal.is_empty()
    }

    /// (shader modules, pipelines) built.
    pub fn counts(&self) -> (usize, usize) {
        let i = self.inner.lock().unwrap();
        (i.mods.len(), i.pipes.values().filter(|p| matches!(p, PState::Ready(_))).count())
    }

    /// Queue depth (waiting + running).
    pub fn backlog(&self) -> usize {
        let q = self.queue.lock().unwrap();
        q.urgent.len() + q.normal.len() + q.running
    }

    /// Stops the workers (queued tasks are dropped) and waits for them. Call before destroying the device objects.
    pub fn shutdown(&self) {
        {
            let mut q = self.queue.lock().unwrap();
            q.stop = true;
            self.stopping.store(true, Relaxed);
            q.urgent.clear();
            q.normal.clear();
            self.wake.notify_all();
            self.park.notify_all();
        }
        let ts: Vec<_> = self.threads.lock().unwrap().drain(..).collect();
        for t in ts {
            let _ = t.join();
        }
    }

    /// Build the AO pipelines during startup so enabling AO in F6 can use them immediately.
    pub fn precompile_ao(&self) {
        let g = self.gate.lock().unwrap_or_else(|p| p.into_inner());
        if g.dead || self.stopping() {
            return;
        }
        self.ao.get_or_init(|| {
            let _use = self.cache_use.read().unwrap_or_else(|p| p.into_inner());
            AmbientOcclusion::new(&self.device, self.cache)
                .inspect_err(|e| n1log!(log::WARN, "summary: n1: ambient occlusion pipelines failed: {e}"))
                .ok()
        });
    }

    pub(crate) fn ao(&self) -> Option<&AmbientOcclusion> {
        self.ao.get().and_then(Option::as_ref)
    }

    /// Destroys every object the store made. The workers must be stopped and the GPU idle.
    pub unsafe fn destroy(&self) {
        crate::compile_log::log_summary();
        let (sc, pa, h) = self.shader_set();
        n1log!(log::INFO, "summary: n1: shaders in use at shutdown: {sc} scene + {pa} particle, text hash {h:016x}");
        self.save_cache();
        // B-223: wait out a merge or save on the startup thread, then mark `cache` gone before destroying it.
        let mut g = self.gate.lock().unwrap_or_else(|p| p.into_inner());
        g.dead = true;
        let mut i = self.inner.lock().unwrap();
        unsafe {
            for (_, s) in i.pipes.drain() {
                if let PState::Ready(p) = s {
                    self.device.destroy_pipeline(p, None);
                }
            }
            for m in i.mods.drain(..) {
                self.device.destroy_shader_module(m.module, None);
            }
            for (_, layout) in i.velocity_layouts.drain() {
                self.device.destroy_pipeline_layout(layout, None);
            }
            for (_, (sl, pl)) in i.layouts.drain() {
                self.device.destroy_pipeline_layout(pl, None);
                self.device.destroy_descriptor_set_layout(sl, None);
            }
            if let Some(ao) = self.ao() {
                ao.destroy(&self.device);
            }
            self.device.destroy_pipeline_cache(self.cache, None);
        }
        drop(g);
    }

    // ---- layouts ----

    pub fn mat_layout(&self, ntex: usize) -> Result<(vk::DescriptorSetLayout, vk::PipelineLayout)> {
        let mut i = self.inner.lock().unwrap();
        if let Some(&l) = i.layouts.get(&ntex) {
            return Ok(l);
        }
        unsafe {
            let fr = vk::ShaderStageFlags::FRAGMENT;
            let mut bindings = vec![
                vk::DescriptorSetLayoutBinding::default()
                    .binding(1)
                    .descriptor_type(vk::DescriptorType::UNIFORM_BUFFER)
                    .descriptor_count(1)
                    .stage_flags(fr),
            ];
            for k in 0..ntex {
                bindings.push(
                    vk::DescriptorSetLayoutBinding::default()
                        .binding(2 + k as u32)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .descriptor_count(1)
                        .stage_flags(fr),
                );
            }
            let sl = self
                .device
                .create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(&bindings), None)?;
            let layouts = [self.set0_layout, self.lm_layout, sl];
            // Same-frame A/B (`ab.rs`): the scene shaders read a push constant. Off, the layout has no range.
            let ab_range = [vk::PushConstantRange {
                stage_flags: vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT,
                offset: 0,
                size: 4,
            }];
            let pl = self.device.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&layouts)
                    .push_constant_ranges(if crate::ab::enabled() { &ab_range } else { &[] }),
                None,
            )?;
            i.layouts.insert(ntex, (sl, pl));
            Ok((sl, pl))
        }
    }

    pub fn velocity_layout(&self, ntex: usize) -> Result<vk::PipelineLayout> {
        let (material, _) = self.mat_layout(ntex)?;
        let mut i = self.inner.lock().unwrap();
        if let Some(&layout) = i.velocity_layouts.get(&ntex) {
            return Ok(layout);
        }
        let ranges = [crate::vkr::motion::PUSH_RANGE];
        let layout = unsafe {
            self.device.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default()
                .set_layouts(&[self.set0_layout, self.lm_layout, material]).push_constant_ranges(&ranges), None)?
        };
        i.velocity_layouts.insert(ntex, layout);
        Ok(layout)
    }

    // ---- shader modules ----

    /// SPIR-V for WGSL source, from the disk cache when it has it.
    fn spirv_cached(&self, src: &str, caps: naga::valid::Capabilities) -> Result<(Arc<Vec<u32>>, u64)> {
        let h = fnv(src.as_bytes());
        let file = self.dir.as_ref().map(|d| d.join(spv_dir()).join(format!("{h:016x}.spv")));
        if let Some(f) = &file
            && let Ok(b) = std::fs::read(f)
            && b.len() % 4 == 0
            && b.len() >= 20
        {
            let words: Vec<u32> = b.chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
            if words[0] == 0x0723_0203 {
                self.ctr.spv_hits.fetch_add(1, Relaxed);
                return Ok((Arc::new(words), h));
            }
        }
        let t = std::time::Instant::now();
        let words = shaders::spirv_caps(src, caps)?;
        self.ctr.naga_us.fetch_add(t.elapsed().as_micros() as u64, Relaxed);
        self.ctr.spv_misses.fetch_add(1, Relaxed);
        if let Some(f) = &file {
            let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
            let tmp = f.with_extension(format!("tmp{}", std::process::id()));
            if std::fs::write(&tmp, bytes).is_ok() {
                let _ = std::fs::rename(&tmp, f);
            }
        }
        Ok((Arc::new(words), h))
    }

    fn spv_path(&self, name: &str) -> Option<PathBuf> {
        self.dir.as_ref().map(|d| d.join(spv_dir()).join(format!("{name}.spv")))
    }

    /// SPIR-V by its name in the disk cache (`{hash:016x}` for scene shaders, `p{hash:016x}` for particles).
    pub fn read_spv(&self, name: &str) -> Option<Vec<u32>> {
        let b = std::fs::read(self.spv_path(name)?).ok()?;
        if b.len() < 20 || b.len() % 4 != 0 {
            return None;
        }
        let w: Vec<u32> = b.chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
        (w[0] == 0x0723_0203).then_some(w)
    }

    /// The module id for a key, when it is built.
    pub fn module_lookup(&self, key: u64) -> Option<u32> {
        match self.inner.lock().unwrap().by_key.get(&key) {
            Some(MState::Ready(id)) => Some(*id),
            _ => None,
        }
    }

    pub fn module(&self, id: u32) -> (vk::ShaderModule, usize) {
        let i = self.inner.lock().unwrap();
        let m = &i.mods[id as usize];
        (m.module, m.ntex)
    }

    /// One stage's module for pipeline `id` (see `shaders::stage_module`); the caller destroys what `Some` holds.
    unsafe fn stage(&self, id: u32, entry: &std::ffi::CStr) -> Result<(vk::ShaderModule, Option<vk::ShaderModule>)> {
        let (module, words) = {
            let i = self.inner.lock().unwrap();
            let m = &i.mods[id as usize];
            (m.module, m.words.clone())
        };
        unsafe { shaders::stage_module(&self.device, module, words.as_deref().map_or(&[], |w| w), entry.to_str().unwrap_or("")) }
    }

    pub fn ntex_of(&self, id: u32) -> usize {
        self.inner.lock().unwrap().mods[id as usize].ntex
    }

    /// The module for `key`, waiting (briefly) for whoever claimed it to finish.
    fn wait_module(&self, key: u64, origin: Origin) -> Option<u32> {
        // B-248: the startup step's jobs must not give up on a module another worker is still building (a cold naga
        // build can take seconds under load): the pipelines after it would be skipped and built late, in play.
        wait_ready(&self.inner, key, if origin == Origin::Startup { 120_000 } else { 2000 })
    }

    /// Claims `key` for building: true when the caller must build it (nobody has).
    fn claim_module(&self, key: u64) -> bool {
        let mut i = self.inner.lock().unwrap();
        if i.by_key.contains_key(&key) {
            return false;
        }
        i.by_key.insert(key, MState::Building);
        true
    }

    fn finish_module(&self, key: u64, r: Result<(vk::ShaderModule, usize, u64)>, words: &[u32], particle: bool, origin: Origin, ms: f64) -> Option<u32> {
        let mut i = self.inner.lock().unwrap();
        match r {
            Ok((module, ntex, spv)) => {
                let distortion = shaders::entry_points(words).iter().any(|(_, name, _)| name == "fs_distortion");
                let words = shaders::split_entries().then(|| Arc::new(words.to_vec()));
                i.mods.push(ModEntry { module, ntex, key, spv, particle, words, distortion });
                let id = i.mods.len() as u32 - 1;
                i.by_key.insert(key, MState::Ready(id));
                match origin {
                    Origin::Startup => self.ctr.shaders_startup.fetch_add(1, Relaxed),
                    Origin::Live => self.ctr.shaders_live.fetch_add(1, Relaxed),
                };
                crate::compile_log::record(if particle { "part_module" } else { "scene_shader" }, &format!("{key:016x}"), (ms * 1e3) as u64, false);
                if self.log_misses && origin == Origin::Live {
                    eprintln!("n1ffi: live shader {key:016x} built in {ms:.1} ms (startup done: {})", self.startup_done.load(Relaxed));
                }
                Some(id)
            }
            Err(e) => {
                i.by_key.insert(key, MState::Failed);
                self.ctr.failed.fetch_add(1, Relaxed);
                n1log!(log::WARN, "n1ffi: shader {key:016x}: {e:#}");
                None
            }
        }
    }

    fn make_module(&self, words: &[u32]) -> Result<vk::ShaderModule> {
        Ok(unsafe { self.device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(words), None)? })
    }

    /// Builds a scene material shader (if nobody has): WGSL assembly, SPIR-V (disk cache or naga), module. Returns the
    /// module id when it is, or becomes, ready; `None` when another thread is still building it, or it failed.
    pub fn build_scene_shader(&self, key: u64, c: &Compiled, flags: ShaderFlags, origin: Origin) -> Option<u32> {
        if !self.claim_module(key) {
            return self.wait_module(key, origin);
        }
        self.build_scene_shader_claimed(key, c, flags, origin)
    }

    fn build_scene_shader_claimed(&self, key: u64, c: &Compiled, flags: ShaderFlags, origin: Origin) -> Option<u32> {
        let t = std::time::Instant::now();
        let r = (|| {
            let sample_shading = self.sgssaa && !flags.translucent && !c.soft;
            let mut src = shaders::scene_source(c, flags, sample_shading);
            let mut caps = shaders::ab_caps();
            caps.set(naga::valid::Capabilities::MULTISAMPLED_SHADING, sample_shading);
            if flags.masked && !crate::ab::enabled() {
                src.push_str(include_str!("velocity_vertex.wgsl"));
                src.push_str(include_str!("velocity_masked.wgsl"));
                caps.insert(naga::valid::Capabilities::IMMEDIATES);
            }
            let (words, h) = self.spirv_cached(&src, caps)?;
            Ok(((self.make_module(&words)?, c.ntex, h), words))
        })();
        let (r, words) = match r {
            Ok((m, w)) => (Ok(m), w),
            Err(e) => (Err(e), Arc::default()),
        };
        self.finish_module(key, r, &words, false, origin, t.elapsed().as_secs_f64() * 1e3)
    }

    /// Builds a scene shader from the disk cache alone (a manifest entry): no WGSL, no packages. `None` if the SPIR-V
    /// isn't there (the caller falls back to enumeration) or it failed.
    pub fn build_scene_shader_cached(&self, key: u64, spv: u64, ntex: usize, origin: Origin) -> Option<u32> {
        if !self.claim_module(key) {
            return self.wait_module(key, origin);
        }
        let t = std::time::Instant::now();
        let w = self.read_spv(&format!("{spv:016x}"));
        let r = match &w {
            Some(w) => {
                self.ctr.spv_hits.fetch_add(1, Relaxed);
                self.make_module(w).map(|m| (m, ntex, spv)).map_err(Into::into)
            }
            None => {
                // Not a failure: the caller will enumerate instead, which builds it from its WGSL.
                self.inner.lock().unwrap().by_key.remove(&key);
                return None;
            }
        };
        self.finish_module(key, r, w.as_deref().unwrap_or(&[]), false, origin, t.elapsed().as_secs_f64() * 1e3)
    }

    /// A particle module from the disk cache (a manifest entry).
    pub fn build_particle_module_cached(&self, key: u64, origin: Origin) -> Option<u32> {
        if !self.claim_module(key) {
            return self.wait_module(key, origin);
        }
        let w = self.read_spv(&format!("p{key:016x}"));
        let r = match &w {
            Some(w) => self.make_module(w).map(|m| (m, 0, key)).map_err(Into::into),
            None => {
                self.inner.lock().unwrap().by_key.remove(&key);
                return None;
            }
        };
        self.finish_module(key, r, w.as_deref().unwrap_or(&[]), true, origin, 0.0)
    }

    /// A module from SPIR-V words already in hand (particle materials), keyed by `key` (hash of its WGSL).
    pub fn module_from_spv(&self, key: u64, words: &[u32], origin: Origin) -> Option<u32> {
        if !self.claim_module(key) {
            return self.wait_module(key, origin);
        }
        if let Some(f) = self.spv_path(&format!("p{key:016x}"))
            && !f.exists()
        {
            let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
            let tmp = f.with_extension(format!("tmp{}", std::process::id()));
            if std::fs::write(&tmp, bytes).is_ok() {
                let _ = std::fs::rename(&tmp, &f);
            }
        }
        if self.startup_done.load(Relaxed) && origin == Origin::Live {
            self.ctr.late_shaders.fetch_add(1, Relaxed);
        }
        let r = self.make_module(words).map(|m| (m, 0, key)).map_err(Into::into);
        self.finish_module(key, r, words, true, origin, 0.0)
    }

    /// Asks for a scene shader without waiting: the render thread's call when a material arrives whose shader isn't
    /// built. `after`: pipelines to make once it is.
    pub fn want_scene_shader(self: &Arc<Self>, key: u64, c: Compiled, flags: ShaderFlags, after: Vec<(u8, bool)>) {
        if !self.claim_module(key) {
            return;
        }
        if self.startup_done.load(Relaxed) {
            self.ctr.late_shaders.fetch_add(1, Relaxed);
        }
        self.spawn(
            true,
            Box::new(move |s| {
                if let Some(id) = s.build_scene_shader_claimed(key, &c, flags, Origin::Live) {
                    for (blend, skin) in after {
                        s.build_scene_pipe(SceneKey { shader: id, blend, depth_read_only: scene_depth_read_only(c.soft, blend), skin, distortion: false, velocity: false, god_mask: None, cull: 0, masks: false }, Origin::Live);
                    }
                }
            }),
        );
    }

    // ---- pipelines ----

    pub fn pipe_lookup(&self, k: AnyKeyRef) -> Option<vk::Pipeline> {
        let k = match k {
            AnyKeyRef::Scene(s) => AnyKey::Scene(s),
            AnyKeyRef::Part(p) => AnyKey::Part(p),
        };
        match self.inner.lock().unwrap().pipes.get(&k) {
            Some(PState::Ready(p)) => Some(*p),
            _ => None,
        }
    }

    fn claim_pipe(&self, k: AnyKey) -> bool {
        let mut i = self.inner.lock().unwrap();
        if i.pipes.contains_key(&k) {
            return false;
        }
        i.pipes.insert(k, PState::Building);
        true
    }

    fn finish_pipe(&self, k: AnyKey, r: Result<vk::Pipeline>, origin: Origin, us: u64) -> Option<vk::Pipeline> {
        let mut i = self.inner.lock().unwrap();
        self.ctr.pipe_us.fetch_add(us, Relaxed);
        self.ctr.pipe_max_us.fetch_max(us, Relaxed);
        match r {
            Ok(p) => {
                i.pipes.insert(k, PState::Ready(p));
                match origin {
                    Origin::Startup => self.ctr.pipes_startup.fetch_add(1, Relaxed),
                    Origin::Live => self.ctr.pipes_live.fetch_add(1, Relaxed),
                };
                crate::compile_log::record(if matches!(k, AnyKey::Part(_)) { "part_pipe" } else { "scene_pipe" }, &format!("{k:?}"), us, false);
                if self.log_misses && origin == Origin::Live {
                    eprintln!("n1ffi: live pipeline {k:?} built in {:.1} ms (startup done: {})", us as f64 / 1e3, self.startup_done.load(Relaxed));
                }
                Some(p)
            }
            Err(e) => {
                i.pipes.insert(k, PState::Failed);
                self.ctr.failed.fetch_add(1, Relaxed);
                n1log!(log::WARN, "n1ffi: pipeline {k:?}: {e:#}");
                None
            }
        }
    }

    /// Builds a scene pipeline (if nobody has) on the calling thread.
    pub fn build_scene_pipe(&self, k: SceneKey, origin: Origin) -> Option<vk::Pipeline> {
        if !self.claim_pipe(AnyKey::Scene(k)) {
            return self.pipe_lookup(AnyKeyRef::Scene(k));
        }
        let pipe = self.build_scene_pipe_claimed(k, origin);
        if origin == Origin::Startup && crate::vkr::distortion::enabled() && pipe.is_some() && !k.distortion && !k.masks
            && self.inner.lock().unwrap().mods[k.shader as usize].distortion
        {
            self.build_scene_pipe(SceneKey { depth_read_only: true, distortion: true, ..k }, origin);
        }
        pipe
    }

    fn build_scene_pipe_claimed(&self, k: SceneKey, origin: Origin) -> Option<vk::Pipeline> {
        let t = std::time::Instant::now();
        let r = self.create_scene_pipe(k);
        self.finish_pipe(AnyKey::Scene(k), r, origin, t.elapsed().as_micros() as u64)
    }

    /// The render thread's request: build it on a worker, urgently, and report it as a miss if startup is over.
    pub fn want_scene_pipe(self: &Arc<Self>, k: SceneKey) {
        if !self.claim_pipe(AnyKey::Scene(k)) {
            return;
        }
        if self.startup_done.load(Relaxed) {
            self.ctr.late_pipes.fetch_add(1, Relaxed);
        }
        self.spawn(
            true,
            Box::new(move |s| {
                s.build_scene_pipe_claimed(k, Origin::Live);
            }),
        );
    }

    /// B-199: a pipeline the level preload expects to need: built on a worker behind urgent work, and not counted as
    /// late (nothing is waiting for it yet).
    pub fn prewarm_scene_pipe(self: &Arc<Self>, k: SceneKey) {
        if !self.claim_pipe(AnyKey::Scene(k)) {
            return;
        }
        self.spawn(
            false,
            Box::new(move |s| {
                s.build_scene_pipe_claimed(k, Origin::Live);
            }),
        );
    }

    pub fn build_part_pipe(&self, k: PartKey, origin: Origin) -> Option<vk::Pipeline> {
        if !self.claim_pipe(AnyKey::Part(k)) {
            return self.pipe_lookup(AnyKeyRef::Part(k));
        }
        let pipe = self.build_part_pipe_claimed(k, origin);
        if origin == Origin::Startup && crate::vkr::distortion::enabled() && pipe.is_some() && !k.distortion
            && self.inner.lock().unwrap().mods[k.module as usize].distortion
        {
            self.build_part_pipe(PartKey { distortion: true, ..k }, origin);
        }
        pipe
    }

    fn build_part_pipe_claimed(&self, k: PartKey, origin: Origin) -> Option<vk::Pipeline> {
        let t = std::time::Instant::now();
        let r = self.create_part_pipe(k);
        self.finish_pipe(AnyKey::Part(k), r, origin, t.elapsed().as_micros() as u64)
    }

    pub fn want_part_pipe(self: &Arc<Self>, k: PartKey) {
        if !self.claim_pipe(AnyKey::Part(k)) {
            return;
        }
        if self.startup_done.load(Relaxed) {
            self.ctr.late_pipes.fetch_add(1, Relaxed);
        }
        self.spawn(
            true,
            Box::new(move |s| {
                s.build_part_pipe_claimed(k, Origin::Live);
            }),
        );
    }

    fn create_scene_pipe(&self, key: SceneKey) -> Result<vk::Pipeline> {
        let ntex = self.ntex_of(key.shader);
        let layout = if key.velocity { self.velocity_layout(ntex)? } else { self.mat_layout(ntex)?.1 };
        unsafe {
            let vs_entry = match (key.velocity, key.skin) {
                (false, false) => c"vs",
                (false, true) => c"vs_skin",
                (true, false) => c"vs_velocity_masked",
                (true, true) => c"vs_velocity_masked_skin",
            };
            let (vs_module, vs_own) = self.stage(key.shader, vs_entry)?;
            let fs_entry = match key.god_mask {
                None if key.velocity => c"fs_velocity_masked",
                None if key.distortion => c"fs_distortion",
                None => if key.masks { c"fs" } else { c"fs_nomask" },
                Some(false) => c"fs_god_block",
                Some(true) => c"fs_god_sky",
            };
            let (fs_module, fs_own) = self.stage(key.shader, fs_entry)?;
            let blend = if key.velocity { Some(crate::vkr::motion::velocity_blend()) }
                else if key.distortion { Some(distortion_blend()) } else { blend_state(key.blend) };
            let depth_write = key.blend < 2 && !key.depth_read_only && !key.distortion && !key.velocity;
            let stages = [
                vk::PipelineShaderStageCreateInfo::default()
                    .stage(vk::ShaderStageFlags::VERTEX)
                    .module(vs_module)
                    .name(vs_entry),
                vk::PipelineShaderStageCreateInfo::default()
                    .stage(vk::ShaderStageFlags::FRAGMENT)
                    .module(fs_module)
                    .name(fs_entry),
            ];
            let stride = if key.skin {
                std::mem::size_of::<assetdb::SkinVertex>()
            } else {
                std::mem::size_of::<crate::vkr::Vertex>()
            } as u32;
            let bindings =
                [vk::VertexInputBindingDescription { binding: 0, stride, input_rate: vk::VertexInputRate::VERTEX }];
            let attr = |location, format, offset| vk::VertexInputAttributeDescription {
                location,
                binding: 0,
                format,
                offset,
            };
            let attrs: Vec<vk::VertexInputAttributeDescription> = if key.skin {
                vec![
                    attr(0, vk::Format::R32G32B32_SFLOAT, 0),
                    attr(1, vk::Format::R32G32B32_SFLOAT, 12),
                    attr(2, vk::Format::R32G32_SFLOAT, 24),
                    attr(3, vk::Format::R8G8B8A8_UINT, 32),
                    attr(4, vk::Format::R8G8B8A8_UNORM, 36),
                    attr(5, vk::Format::R32G32B32A32_SFLOAT, 40),
                ]
            } else {
                vec![
                    attr(0, vk::Format::R32G32B32_SFLOAT, 0),
                    attr(1, vk::Format::R32G32B32_SFLOAT, 12),
                    attr(2, vk::Format::R32G32B32A32_SFLOAT, 24),
                    attr(3, vk::Format::R32G32_SFLOAT, 40),
                    attr(4, vk::Format::R32G32_SFLOAT, 48),
                    attr(5, vk::Format::R8G8B8A8_UNORM, 56),
                    attr(6, vk::Format::R32G32B32A32_SFLOAT, 60),
                ]
            };
            let vi = vk::PipelineVertexInputStateCreateInfo::default()
                .vertex_binding_descriptions(&bindings)
                .vertex_attribute_descriptions(&attrs);
            let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
            let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
            // naga flips clip-space Y, so wgpu's Ccw is COUNTER_CLOCKWISE here; a mirrored transform flips it.
            let rs = vk::PipelineRasterizationStateCreateInfo::default()
                .polygon_mode(vk::PolygonMode::FILL)
                .cull_mode(crate::vkr::cull_mode(key.cull & 1 != 0))
                .front_face(crate::vkr::front_face(key.cull & 2 != 0))
                .line_width(1.0);
            let multisampled = depth_write && key.god_mask.is_none();
            let mut ms = vk::PipelineMultisampleStateCreateInfo::default()
                .rasterization_samples(if multisampled { self.samples } else { vk::SampleCountFlags::TYPE_1 });
            if multisampled && self.sgssaa {
                ms = ms.sample_shading_enable(true).min_sample_shading(1.0);
            }
            let ds = vk::PipelineDepthStencilStateCreateInfo::default()
                .depth_test_enable(true)
                .depth_write_enable(depth_write)
                .depth_compare_op(if key.velocity || key.distortion || key.god_mask.is_some() { vk::CompareOp::GREATER_OR_EQUAL } else { vk::CompareOp::GREATER }); // reverse Z
            let att = [blend
                .unwrap_or(vk::PipelineColorBlendAttachmentState::default().color_write_mask(vk::ColorComponentFlags::RGBA))];
            let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
            let dyns = [
                vk::DynamicState::VIEWPORT,
                vk::DynamicState::SCISSOR,
                vk::DynamicState::CULL_MODE,
                vk::DynamicState::FRONT_FACE,
            ];
            let n_dyn = if self.dyn_cull { 4 } else { 2 };
            let dy = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyns[..n_dyn]);
            let formats = [if key.velocity { crate::vkr::motion::FORMAT } else if key.distortion { DISTORTION_FORMAT } else if key.god_mask.is_some() { vk::Format::R8_UNORM } else { HDR_FORMAT }];
            let mut rendering = vk::PipelineRenderingCreateInfo::default()
                .color_attachment_formats(&formats)
                .depth_attachment_format(DEPTH_FORMAT);
            let info = vk::GraphicsPipelineCreateInfo::default()
                .stages(&stages)
                .vertex_input_state(&vi)
                .input_assembly_state(&ia)
                .viewport_state(&vp)
                .rasterization_state(&rs)
                .multisample_state(&ms)
                .depth_stencil_state(&ds)
                .color_blend_state(&cb)
                .dynamic_state(&dy)
                .layout(layout)
                .push_next(&mut rendering);
            let _use = self.cache_use.read().unwrap_or_else(|p| p.into_inner());
            let pipe = self.device.create_graphics_pipelines(self.cache, &[info], None);
            for m in [vs_own, fs_own].into_iter().flatten() {
                self.device.destroy_shader_module(m, None);
            }
            Ok(pipe.map_err(|(_, e)| anyhow!("pipeline {key:?}: {e}"))?[0])
        }
    }

    fn create_part_pipe(&self, key: PartKey) -> Result<vk::Pipeline> {
        let mesh = key.variant == 2;
        unsafe {
            let blend = if key.distortion { Some(distortion_blend()) } else { blend_state(key.blend) };
            let entry = match key.variant {
                0 => c"vs_sprite",
                1 => c"vs_velocity",
                _ => c"vs_mesh",
            };
            let (vs_module, vs_own) = self.stage(key.module, entry)?;
            let fs_entry = if key.distortion { c"fs_distortion" } else { c"fs" };
            let (fs_module, fs_own) = self.stage(key.module, fs_entry)?;
            let stages = [
                vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX).module(vs_module).name(entry),
                vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT).module(fs_module).name(fs_entry),
            ];
            let f4 = vk::Format::R32G32B32A32_SFLOAT;
            let sprite_binds =
                [vk::VertexInputBindingDescription { binding: 0, stride: 80, input_rate: vk::VertexInputRate::INSTANCE }];
            let sprite_attrs: Vec<_> = (0..5)
                .map(|k| vk::VertexInputAttributeDescription { location: k, binding: 0, format: f4, offset: k * 16 })
                .collect();
            let mesh_binds = [
                vk::VertexInputBindingDescription { binding: 0, stride: 32, input_rate: vk::VertexInputRate::VERTEX },
                vk::VertexInputBindingDescription { binding: 1, stride: 80, input_rate: vk::VertexInputRate::INSTANCE },
            ];
            let mut mesh_attrs = vec![
                vk::VertexInputAttributeDescription { location: 0, binding: 0, format: vk::Format::R32G32B32_SFLOAT, offset: 0 },
                vk::VertexInputAttributeDescription { location: 1, binding: 0, format: vk::Format::R32G32B32_SFLOAT, offset: 12 },
                vk::VertexInputAttributeDescription { location: 2, binding: 0, format: vk::Format::R32G32_SFLOAT, offset: 24 },
            ];
            for k in 0..5u32 {
                mesh_attrs.push(vk::VertexInputAttributeDescription { location: 3 + k, binding: 1, format: f4, offset: k * 16 });
            }
            let vi = if mesh {
                vk::PipelineVertexInputStateCreateInfo::default()
                    .vertex_binding_descriptions(&mesh_binds)
                    .vertex_attribute_descriptions(&mesh_attrs)
            } else {
                vk::PipelineVertexInputStateCreateInfo::default()
                    .vertex_binding_descriptions(&sprite_binds)
                    .vertex_attribute_descriptions(&sprite_attrs)
            };
            let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
            let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
            let rs = vk::PipelineRasterizationStateCreateInfo::default()
                .polygon_mode(vk::PolygonMode::FILL)
                .cull_mode(if mesh && !key.two_sided { vk::CullModeFlags::BACK } else { vk::CullModeFlags::NONE })
                .front_face(vk::FrontFace::COUNTER_CLOCKWISE)
                .line_width(1.0);
            let ms = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
            let ds = vk::PipelineDepthStencilStateCreateInfo::default()
                .depth_test_enable(true)
                .depth_write_enable(mesh && key.blend < 2 && !key.distortion)
                .depth_compare_op(if key.distortion { vk::CompareOp::GREATER_OR_EQUAL } else { vk::CompareOp::GREATER });
            let att = [blend
                .unwrap_or(vk::PipelineColorBlendAttachmentState::default().color_write_mask(vk::ColorComponentFlags::RGBA))];
            let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
            let dyns = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
            let dy = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyns);
            let formats = [if key.distortion { DISTORTION_FORMAT } else { HDR_FORMAT }];
            let mut rendering = vk::PipelineRenderingCreateInfo::default()
                .color_attachment_formats(&formats)
                .depth_attachment_format(DEPTH_FORMAT);
            let info = vk::GraphicsPipelineCreateInfo::default()
                .stages(&stages)
                .vertex_input_state(&vi)
                .input_assembly_state(&ia)
                .viewport_state(&vp)
                .rasterization_state(&rs)
                .multisample_state(&ms)
                .depth_stencil_state(&ds)
                .color_blend_state(&cb)
                .dynamic_state(&dy)
                .layout(self.particle_layout)
                .push_next(&mut rendering);
            let _use = self.cache_use.read().unwrap_or_else(|p| p.into_inner());
            let pipe = self.device.create_graphics_pipelines(self.cache, &[info], None);
            for m in [vs_own, fs_own].into_iter().flatten() {
                self.device.destroy_shader_module(m, None);
            }
            Ok(pipe.map_err(|(_, e)| anyhow!("particle pipeline {key:?}: {e}"))?[0])
        }
    }

    /// A pipeline that the post passes use (any layout, fixed function): not keyed, owned by the renderer.
    pub fn create_post_pipe(
        &self,
        module: vk::ShaderModule,
        layout: vk::PipelineLayout,
        fs: &std::ffi::CStr,
        out: vk::Format,
    ) -> Result<vk::Pipeline> {
        unsafe {
            let stages = [
                vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX).module(module).name(c"vs"),
                vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT).module(module).name(fs),
            ];
            let vi = vk::PipelineVertexInputStateCreateInfo::default();
            let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
            let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
            let rs = vk::PipelineRasterizationStateCreateInfo::default()
                .polygon_mode(vk::PolygonMode::FILL)
                .cull_mode(vk::CullModeFlags::NONE)
                .line_width(1.0);
            let ms = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
            let ds = vk::PipelineDepthStencilStateCreateInfo::default();
            let att = [vk::PipelineColorBlendAttachmentState::default().color_write_mask(vk::ColorComponentFlags::RGBA)];
            let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
            let dyns = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
            let dy = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyns);
            let formats = [out];
            let mut rendering = vk::PipelineRenderingCreateInfo::default().color_attachment_formats(&formats);
            let info = vk::GraphicsPipelineCreateInfo::default()
                .stages(&stages)
                .vertex_input_state(&vi)
                .input_assembly_state(&ia)
                .viewport_state(&vp)
                .rasterization_state(&rs)
                .multisample_state(&ms)
                .depth_stencil_state(&ds)
                .color_blend_state(&cb)
                .dynamic_state(&dy)
                .layout(layout)
                .push_next(&mut rendering);
            let _use = self.cache_use.read().unwrap_or_else(|p| p.into_inner());
            Ok(self
                .device
                .create_graphics_pipelines(self.cache, &[info], None)
                .map_err(|(_, e)| anyhow!("post pipeline {fs:?}: {e}"))?[0])
        }
    }

    // ---- persistence ----

    /// Writes the driver's pipeline cache next to the SPIR-V (atomically). Cheap when nothing new was built.
    /// Saves run under `gate` (one at a time, never after `destroy`, never before the persisted cache was merged).
    pub fn save_cache(&self) {
        let Some(d) = &self.dir else { return };
        let g = self.gate.lock().unwrap_or_else(|p| p.into_inner());
        if g.dead || !g.loaded {
            return;
        }
        let built = self.ctr.pipes_startup.load(Relaxed) + self.ctr.pipes_live.load(Relaxed);
        if self.cache_dirty_at.swap(built, Relaxed) == built && built != 0 {
            return;
        }
        let Ok(data) = (unsafe { self.device.get_pipeline_cache_data(self.cache) }) else { return };
        let f = d.join("pipeline_cache.bin");
        let tmp = f.with_extension(format!("tmp{}", std::process::id()));
        if std::fs::write(&tmp, &data).is_ok() {
            let _ = std::fs::rename(&tmp, &f);
            self.ctr.saved_pipes.store(built, Relaxed);
        }
    }
}

/// Everything built so far, by persistent key (not store ids): what the next boot should build before play.
#[derive(Default, Debug, Clone, PartialEq)]
pub struct Snapshot {
    /// (skey, spv name, ntex)
    pub scene_mods: Vec<(u64, u64, usize)>,
    /// (skey, blend, skin, depth_read_only)
    pub scene_pipes: Vec<(u64, u8, bool, bool, bool)>,
    pub part_mods: Vec<u64>,
    /// (module key, blend, two_sided, variant)
    pub part_pipes: Vec<(u64, u8, bool, u8)>,
}

impl Store {
    pub fn snapshot(&self) -> Snapshot {
        let i = self.inner.lock().unwrap();
        let mut sn = Snapshot::default();
        for m in &i.mods {
            if m.particle {
                sn.part_mods.push(m.key);
            } else {
                sn.scene_mods.push((m.key, m.spv, m.ntex));
            }
        }
        for (k, st) in &i.pipes {
            if !matches!(st, PState::Ready(_)) {
                continue;
            }
            match k {
                // Read-only-depth (soft-edge) pipelines too: they are the ones play asks for, and a manifest without
                // them replayed the wrong variant and left these to be built in play (PR #57 review note, B-198).
                AnyKey::Scene(k) if !k.distortion && !k.velocity => sn.scene_pipes.push((i.mods[k.shader as usize].key, k.blend, k.skin, k.depth_read_only, k.masks)),
                AnyKey::Part(k) if !k.distortion => sn.part_pipes.push((i.mods[k.module as usize].key, k.blend, k.two_sided, k.variant)),
                _ => {}
            }
        }
        sn.scene_mods.sort();
        sn.scene_pipes.sort();
        sn.part_mods.sort();
        sn.part_pipes.sort();
        sn
    }

    /// B-418 diagnostic: (scene modules, particle modules, hash of the sorted SPIR-V text hashes of both). Two boots that
    /// run the same shader text have the same hash whatever their material keys, so it shows which text a boot used.
    pub fn shader_set(&self) -> (usize, usize, u64) {
        let i = self.inner.lock().unwrap();
        let mut v: Vec<(bool, u64)> = i.mods.iter().map(|m| (m.particle, m.spv)).collect();
        v.sort();
        let mut b = Vec::with_capacity(v.len() * 9);
        for (p, h) in &v {
            b.push(*p as u8);
            b.extend_from_slice(&h.to_le_bytes());
        }
        (v.iter().filter(|x| !x.0).count(), v.iter().filter(|x| x.0).count(), fnv(&b))
    }

    /// The settings that change scene shader text or pipeline state for this store (multisampling), for the manifest header.
    pub fn shading(&self) -> String {
        format!("{}{}", self.samples.as_raw(), if self.sgssaa { "ss" } else { "" })
    }

    pub fn set_manifest_header(&self, h: String) {
        *self.manifest_header.lock().unwrap() = h;
    }

    pub fn dir(&self) -> Option<&std::path::Path> {
        self.dir.as_deref()
    }
}

#[derive(Clone, Copy)]
pub enum AnyKeyRef {
    Scene(SceneKey),
    Part(PartKey),
}

/// Polls (1 ms apart, at most `limit` times) until `key` is ready; `None` if it failed, isn't known, or is still
/// building at the end.
fn wait_ready(inner: &Mutex<Inner>, key: u64, limit: u32) -> Option<u32> {
    for _ in 0..limit {
        match inner.lock().unwrap().by_key.get(&key) {
            Some(MState::Ready(id)) => return Some(*id),
            Some(MState::Building) => {}
            _ => return None,
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
    None
}

#[cfg(test)]
mod wait_tests {
    use super::*;

    fn building(key: u64) -> Arc<Mutex<Inner>> {
        let inner = Arc::new(Mutex::new(Inner::default()));
        inner.lock().unwrap().by_key.insert(key, MState::Building);
        inner
    }

    fn ready_after(inner: &Arc<Mutex<Inner>>, key: u64, ms: u64) -> std::thread::JoinHandle<()> {
        let i = inner.clone();
        std::thread::spawn(move || {
            std::thread::sleep(std::time::Duration::from_millis(ms));
            i.lock().unwrap().by_key.insert(key, MState::Ready(5));
        })
    }

    #[test]
    fn waits_for_a_module_another_worker_is_building() {
        let inner = building(1);
        let h = ready_after(&inner, 1, 300);
        assert_eq!(wait_ready(&inner, 1, 5000), Some(5));
        h.join().unwrap();
    }

    #[test]
    fn a_short_limit_gives_up_while_it_is_still_building() {
        // What the 2 s limit did to a startup job whose module took longer: the caller saw `None` and skipped the
        // pipelines.
        let inner = building(1);
        let h = ready_after(&inner, 1, 300);
        assert_eq!(wait_ready(&inner, 1, 50), None);
        h.join().unwrap();
    }

    #[test]
    fn a_failed_or_unknown_module_returns_at_once() {
        let inner = Arc::new(Mutex::new(Inner::default()));
        inner.lock().unwrap().by_key.insert(1, MState::Failed);
        assert_eq!(wait_ready(&inner, 1, 120_000), None);
        assert_eq!(wait_ready(&inner, 2, 120_000), None);
    }
}
