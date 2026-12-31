//! The ash renderer, recorded straight into a command buffer the host owns. No queue, no submission, no semaphores:
//! the host submits its own command buffer and tells us, by serial number, which of its submissions have completed
//! so we can reuse per-frame memory and free garbage.
//!
//! N12: N8's compiled materials (one shader per material graph, `matdef`), directional vertex light and lightmaps
//! (three coefficients), the terrain vertex-colour blend, N10's sun/sky/fog/dynamic lights/light environments, all
//! rendered into a linear RGBA16F target (so blending is linear) and resolved onto the host's target by the game's
//! own post chain (W4: grade, DOF + bloom, gamma 2.2; n1ffi/src/post.wgsl) or a gamma-only copy.
//!
//! Coordinates: the matdef shader works in N8's Y-up world. Meshes stay in UE3 local space; the model matrix is
//! uploaded as M*S and the view-projection as S*VP (S swaps Y and Z), so clip positions are unchanged and shading
//! happens in Y-up. S is a reflection, so the tangent's bitangent sign is negated at upload.
//!
//! Memory: gpu-allocator sub-allocates. Vertex/index buffers, the light word buffer and the per-frame slot buffers
//! are host-visible; textures and render targets are device-local (textures uploaded through staging buffers
//! recorded at the start of the next `record`).

use crate::log::{self, n1log};
use crate::light::{Globals, Knobs, Lighting, POST_TAPS, POST_VECS};
use crate::shaders;
use crate::store::{NO_SHADER, SceneKey, Store};
use anyhow::{Result, anyhow, bail};
use ash::vk;
use assetdb::{ComponentLight, SkinVertex};
use gpu_allocator::MemoryLocation;
use gpu_allocator::vulkan::{
    Allocation, AllocationCreateDesc, AllocationScheme, Allocator, AllocatorCreateDesc,
};
use matdef::shader::ShaderFlags;
use matdef::{MatDef, Node, TexRef};
use scenekit::{
    Backend, Blend, FrameStats, Instance, MaterialDesc, MeshDesc, NONE, SectionDesc, TexFormat,
    TextureDesc,
};
use std::collections::{HashMap, HashSet};
use std::sync::Arc;

mod ab;
mod aa;
pub(crate) mod distortion;
pub(crate) mod god_mask;
mod gprof;
pub(crate) mod ao;
mod msaa;
pub(crate) mod motion;
mod outline;
mod pgpu;
use pgpu::ParticlePass;
mod shadow;
mod tgpu;

pub const DEPTH_FORMAT: vk::Format = vk::Format::D32_SFLOAT;
pub const HDR_FORMAT: vk::Format = vk::Format::R16G16B16A16_SFLOAT;
const ALIGN: u64 = 256;
const GLOBALS_AT: u64 = 0;
// Post uniform blocks after the globals (B-310: the globals grew past 256 bytes when the fog volumes joined them,
// and the post blocks written after them overwrote the volumes).
const POST_AT: u64 = 768;
const _: () = assert!(std::mem::size_of::<Globals>() as u64 <= POST_AT);
const POST_SIZE: u64 = (POST_VECS * std::mem::size_of::<[f32; 4]>()) as u64;
const POST_STRIDE: u64 = (POST_SIZE + ALIGN - 1) & !(ALIGN - 1);
// grade, down, blur A h/v, blur B v, composite, copy, then (B-266) the linear composite and up to
// `POST_MATS` post-material passes
const POST_MATS: usize = 3;
// Sets: 0-7 the fixed passes above, from 8 the post materials, then (B-292) the damage pre-pass when it runs before
// the bloom (it is one of the `POST_MATS` taken out of the material list, so it never needs a set of its own beyond
// them), padding, and the last set is the god-rays pass (B-307).
// #56: three more sets before the god-rays one make the pause backdrop's blur (the 4x4 downsample, then the horizontal and the
// vertical blur), recorded on the first paused frame only.
const PAUSE_PASSES: usize = 3;
const POST_PASSES: usize = 9 + POST_MATS + PAUSE_PASSES;
const PAUSE_SET0: usize = POST_PASSES - 1 - PAUSE_PASSES;
const _: () = assert!(8 + POST_MATS <= PAUSE_SET0, "the pause blur's sets must not overlap a material or the damage set");
/// The god-rays target's side: the port's ray pass and its mask are 128x128 (B-313).
const GOD_GRID: u32 = 128;
/// B-313: sky distance used by the legacy depth-based shader in the post chain A/B tool.
const GOD_SKY_DIST: f32 = 5.0e4;

/// The post pipelines one frame draws with (`Renderer::post_set`).
#[derive(Clone)]
struct PostSet {
    god: vk::Pipeline,
    grade: vk::Pipeline,
    down: vk::Pipeline,
    blur: vk::Pipeline,
    comp: vk::Pipeline,
    copy: vk::Pipeline,
    pre: Option<vk::Pipeline>,
    pause: Option<(vk::Pipeline, vk::Pipeline)>,
    mats: Vec<vk::Pipeline>,
}

/// The previous post.wgsl as a module, only with the A/B tool on (feature `post`).
fn post_leg_module(device: &ash::Device) -> Result<Option<(vk::ShaderModule, Vec<u32>)>> {
    if !crate::ab::enabled() {
        return Ok(None);
    }
    let words = shaders::spirv_caps(&shaders::post_legacy_source(), shaders::ab_caps())?;
    let m = unsafe { device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)? };
    Ok(Some((m, if shaders::split_entries() { words } else { Vec::new() })))
}

/// B-320: the legacy composite's ray fade as shader constants [near, 1 / (far - near), 0, 0] (see `godref::depth_fade`).
/// `BOTS_N1_GODFADE=near,far` (UE units) sets it, `BOTS_N1_GODFADE=0` turns it off.
fn god_fade() -> [f32; 4] {
    static F: std::sync::OnceLock<[f32; 4]> = std::sync::OnceLock::new();
    *F.get_or_init(|| {
        let v = std::env::var("BOTS_N1_GODFADE").ok();
        let (near, far) = match v.as_deref() {
            Some("0") => (0.0, 0.0),
            Some(s) => {
                let mut it = s.split(',').filter_map(|x| x.trim().parse::<f32>().ok());
                (it.next().unwrap_or(GOD_FADE.0), it.next().unwrap_or(GOD_FADE.1))
            }
            None => GOD_FADE,
        };
        if far > near { [near, 1.0 / (far - near), 0.0, 0.0] } else { [0.0; 4] }
    })
}
/// B-320: view distances (UE units) over which the rays fade in.
const GOD_FADE: (f32, f32) = (2000.0, 8000.0);
const GAMMA_AT: u64 = POST_AT + POST_STRIDE * POST_PASSES as u64;
const DYN_AT: u64 = GAMMA_AT + 1024;

/// Texture ids of the built-in 1x1 textures.
pub const TEX_GREY: u32 = 0;
pub const TEX_NORMAL: u32 = 1;
pub const TEX_BLACK: u32 = 2;

struct Buf {
    buffer: vk::Buffer,
    alloc: Option<Allocation>,
    cap: u64,
}

impl Buf {
    fn null() -> Buf {
        Buf {
            buffer: vk::Buffer::null(),
            alloc: None,
            cap: 0,
        }
    }
    fn bytes(&mut self) -> &mut [u8] {
        self.alloc
            .as_mut()
            .and_then(|a| a.mapped_slice_mut())
            .expect("host-visible buffer")
    }
}

enum Garbage {
    Buffer(Buf),
    Image(vk::Image, vk::ImageView, Allocation),
    /// The shadow atlas replaced by a larger one: image, every view of it, memory.
    Atlas(vk::Image, Vec<vk::ImageView>, Allocation),
}

struct Tex {
    image: vk::Image,
    view: vk::ImageView,
    alloc: Option<Allocation>,
    /// Two-channel (BC5/DXN) normal map: blue is not stored, the shader rebuilds it.
    bc5: bool,
    /// B-235: uploaded raw for Xenos's gamma curve; materials sampling it wrap the sample in `xe_pwl`.
    gamma: bool,
    /// B-324: `TextureDesc::clamp`.
    clamp: u8,
}

struct GpuMesh {
    vbuf: Buf,
    ibuf: Buf,
    /// Static meshes: byte offset in `vbuf` of a copy of the positions alone (12 bytes a vertex), after the interleaved
    /// vertices. The god-ray mask's position-only draws read it: the same floats at a fifth of the fetch (pr65opt).
    /// None: uploaded with God rays off, or a decal (never an occluder).
    pos_at: Option<u64>,
}

struct Upload {
    staging: Buf,
    image: vk::Image,
    regions: Vec<vk::BufferImageCopy>,
    mips: u32,
}

/// One render target we own (HDR colour, bloom, depth).
struct Rt {
    image: vk::Image,
    view: vk::ImageView,
    alloc: Allocation,
    width: u32,
    height: u32,
}

struct Slot {
    buf: Buf,
    set: vk::DescriptorSet,
    post_sets: [vk::DescriptorSet; POST_PASSES],
    distortion_set: vk::DescriptorSet,
    ao_sets: [vk::DescriptorSet; 2],
    /// Particle globals + instances, and their descriptor set (B-186).
    pbuf: Buf,
    pset: vk::DescriptorSet,
    serial: u64,
}

/// What the game asks for: `[SystemSettings] MaxAnisotropy=4` in its cooked ini (`Xe-C1Engine.ini` inside
/// `Coalesced.ini`). Its texture groups (`TEXTUREGROUP_*`) set no `MinMagFilter`/`MipFilter` of their own, so every
/// group takes the engine default (anisotropic) and the same cap; no group is filtered differently.
const GAME_MAX_ANISO: f32 = 4.0;
const ANISO_OPTIONS: [u32; 5] = [0, 2, 4, 8, 16];

/// Anisotropy for the material sampler: `BOTS_N1_ANISO` (`0`/`1` off, `2`..`16` the cap) or, unset or not a number,
/// the game's own `GAME_MAX_ANISO`; limited to what the device offers. 0.0 means plain trilinear.
/// Whether each shader stage gets a module with only its own entry point (`shaders::split_entries`) by default.
/// Adreno (vendor 0x5143, B-332) and AMD's own drivers without dynamic rendering (GitHub #64: AMD's last GCN 1 driver,
/// 2021) both fail vkCreateGraphicsPipelines with VK_ERROR_UNKNOWN for a stage whose module declares other entry
/// points. `amd_driver` is the driver ID, read only on AMD GPUs (vendor 0x1002). AMD drivers with dynamic rendering
/// (2022 and later) and every other GPU keep shared modules. Same rule as the host's AMD workarounds
/// (src/gfx/vk/dr_shim_policy.h).
fn split_entries_default(vendor: u32, amd_driver: Option<vk::DriverId>, dynamic_rendering: bool) -> bool {
    split_entries_auto(vendor, amd_driver, dynamic_rendering).0
}

/// `split_entries_default` with its reason, in words the launcher shows the player ("Automatic (on for this GPU)").
fn split_entries_auto(vendor: u32, amd_driver: Option<vk::DriverId>, dynamic_rendering: bool) -> (bool, &'static str) {
    let amd_own = matches!(amd_driver, Some(vk::DriverId::AMD_PROPRIETARY | vk::DriverId::AMD_OPEN_SOURCE));
    if vendor == 0x5143 {
        (true, "Qualcomm Adreno")
    } else if amd_own && !dynamic_rendering {
        (true, "AMD driver without dynamic rendering")
    } else {
        (false, "not needed on this GPU")
    }
}

/// The start-up choice: `BOTS_N1_SPLIT_ENTRIES=1`/`0` forces it (the launcher's "New renderer: separate shader modules"
/// setting arrives the same way, with `BOTS_N1_SPLIT_ENTRIES_FROM=setting` saying so); anything else is the GPU rule.
fn split_entries_decision(
    vendor: u32,
    amd_driver: Option<vk::DriverId>,
    dynamic_rendering: bool,
    env: Option<&str>,
    from: Option<&str>,
) -> shaders::SplitDecision {
    let (auto_on, auto_reason) = split_entries_auto(vendor, amd_driver, dynamic_rendering);
    let forced = match env {
        Some("1") => Some(true),
        Some("0") => Some(false),
        _ => None,
    };
    let source = match (forced, from) {
        (None, _) => shaders::SplitSource::Auto,
        (Some(_), Some("setting")) => shaders::SplitSource::Setting,
        (Some(_), _) => shaders::SplitSource::Env,
    };
    shaders::SplitDecision { on: forced.unwrap_or(auto_on), source, auto_on, auto_reason }
}

fn aniso_level(requested: Option<&str>, supported: bool, device_max: f32) -> f32 {
    let want = requested.and_then(|v| v.trim().parse::<f32>().ok()).unwrap_or(GAME_MAX_ANISO);
    if !supported || want < 2.0 {
        return 0.0;
    }
    want.min(16.0).min(device_max)
}

/// The host's Vulkan objects (it keeps ownership of all of them).
pub struct VkContext {
    pub get_instance_proc_addr: vk::PFN_vkGetInstanceProcAddr,
    pub instance: vk::Instance,
    pub physical_device: vk::PhysicalDevice,
    pub device: vk::Device,
}

/// Where to draw: the host's colour image view (already in `layout`, with its barriers done by the host) and the
/// view rectangle in it.
#[derive(Clone, Copy)]
pub struct Target {
    pub view: vk::ImageView,
    pub layout: vk::ImageLayout,
    pub width: u32,
    pub height: u32,
    pub rect: vk::Rect2D,
    pub clear: Option<[f32; 4]>,
    pub ambient_occlusion_strength: f32,
    pub high_character_shadows: bool,
    pub anisotropic_filtering: u32,
    pub bloom: bool,
    pub depth_of_field: bool,
    pub god_rays: bool,
    pub motion: Option<motion::View>,
}

/// Static vertex as the matdef shader reads it (76 bytes).
#[repr(C)]
#[derive(Clone, Copy, bytemuck::Pod, bytemuck::Zeroable)]
pub struct Vertex {
    pub pos: [f32; 3],
    pub nrm: [f32; 3],
    pub tan: [f32; 4],
    pub uv0: [f32; 2],
    /// Lightmap coordinates (always read).
    pub lm_uv: [f32; 2],
    pub col: [u8; 4],
    /// Material UV sets 1 and 2, read only by materials that sample them.
    pub uv_sets: [f32; 4],
}

/// Farthest vertex from `center`, never less than the cooked `radius`, padded by a relative 1e-4 for rounding.
fn reach_radius(center: [f32; 3], radius: f32, positions: &[[f32; 3]]) -> f32 {
    let far = positions
        .iter()
        .map(|p| ((p[0] - center[0]).powi(2) + (p[1] - center[1]).powi(2) + (p[2] - center[2]).powi(2)).sqrt())
        .fold(0.0f32, f32::max);
    radius.max(far) * 1.0001
}

/// Whether packed light `l` (Y-up position, `l[3]` = 1 / radius) can light any point of the sphere (`c`, `r`). Conservative:
/// a light it rejects is farther than its radius from every point of the sphere by a margin, where the shader's point and
/// spot terms are exactly zero (`x >= 1`).
fn light_reaches(l: &[f32; lightfeed::pack::LIGHT_F32], c: [f32; 3], r: f32) -> bool {
    let d = ((l[0] - c[0]).powi(2) + (l[1] - c[1]).powi(2) + (l[2] - c[2]).powi(2)).sqrt();
    let rad = 1.0 / l[3];
    !(d - r > rad * 1.001 + 1.0) || !d.is_finite() || !rad.is_finite()
}

/// matdef `Instance` (160 bytes).
#[repr(C)]
#[derive(Clone, Copy, bytemuck::Pod, bytemuck::Zeroable)]
pub struct GpuInstance {
    pub model: [f32; 16],
    pub light_base: i32,
    pub flags: u32,
    pub p1: u32,
    pub p2: u32,
    pub sc: [[f32; 4]; 3],
    pub lm_xf: [f32; 4],
    pub cached_shadow: [u32; 4],
}

/// One skinned primitive's per-frame data, built by `skin.rs`.
#[derive(Clone, Copy, Debug)]
pub struct SkinInst {
    pub bone_base: u32,
    pub bone_count: u32,
    pub lod: u32,
    pub transform: [f32; 16],
    pub mesh: u32,
    pub motion_blur_scale: f32,
    /// Light environment index (N1 env handle already mapped), or NONE.
    pub env: u32,
    pub scene_info: u32,
    pub sky: Option<[[f32; 3]; 2]>,
    /// World bounds, UE3 axes.
    pub bounds: [f32; 4],
    /// B-277(e): draw the enemy outline for this instance.
    pub outline: bool,
    pub casts_dynamic_shadow: bool,
    pub occluder: bool,
}

/// One skinned draw: a section of a skinned mesh (`add_skin_mesh` id) for `SkinFrame::insts[instance]`.
#[derive(Clone, Copy, Debug)]
pub struct SkinDraw {
    pub material: u32,
    pub mesh: u32,
    pub first_index: u32,
    pub index_count: u32,
    pub instance: u32,
}

#[derive(Default)]
pub struct SkinFrame {
    pub insts: Vec<SkinInst>,
    pub bones: Vec<[f32; 16]>,
    pub draws: Vec<SkinDraw>,
}

struct MeshInfo {
    vertex_count: u32,
    sections: Vec<SectionDesc>,
    center: [f32; 3],
    radius: f32,
    /// The bounds radius made safe for light culling: at least the farthest vertex from `center` (the cooked radius is not
    /// trusted to hold every vertex).
    reach_radius: f32,
}

pub struct MatInfo {
    /// Store module id; `NO_SHADER` until the shader is built (it is drawn with the grey stand-in meanwhile).
    shader: u32,
    /// The shader's identity (flags + structure), to find it once built.
    skey: u64,
    set: vk::DescriptorSet,
    _params: Buf,
    /// Texture count of the set's layout (`mat_layout(ntex)`), so a retired entry is only reused with the same one.
    ntex: usize,
    pub blend: Blend,
    pub two_sided: bool,
    casts_god_rays: bool,
    /// B-327: the shader reads the scene depth (soft edge), so the draw goes in the read-only-depth pass.
    soft: bool,
    dest: bool,
    distortion: bool,
}

/// B-228: a receiver's baked light as a decal on it sees it (`Renderer::decal_light_source`).
pub enum DecalLightSource<'a> {
    None,
    Words(&'a [u32], [[f32; 4]; 3]),
    Map,
}

enum LightInfo {
    /// Light words for `count` vertices from vertex `base` (three words each), per-coefficient RGB scale.
    Words {
        base: u32,
        count: u32,
        sc: [[f32; 4]; 3],
    },
    Map {
        set: vk::DescriptorSet,
        sc: [[f32; 4]; 3],
        xf: [f32; 4],
    },
    /// B-399: a static mesh with no baked light (`ComponentLight::Unbaked`): lit like a lightless object, with the sun.
    Unbaked,
    NoBake,
}

// The Crib arena floor has five maps, the most on one component in the cooked game.
const CACHED_SHADOWS: usize = 5;
const SHADOW_WORDS: usize = 6;

struct CachedShadows {
    // Texture masks usually share the lightmap set. Only a receiver without a lightmap needs its own.
    set: Option<vk::DescriptorSet>,
    base: u32,
    count: u32,
    maps: Vec<([u32; 4], Option<usize>)>,
}

#[derive(Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord, Debug)]
struct Key {
    shader: u32,
    blend: u8,
    two_sided: bool,
    mirrored: bool,
    skin: bool,
    soft: bool,
    /// Draw with the `fs` entry (cached static lights reach the instance) instead of `fs_nomask`.
    masks: bool,
}

#[derive(Clone, Copy)]
enum ScenePass {
    Main,
    SoftEdges,
    SceneColor,
    Distortion,
}

#[derive(Clone, Copy)]
struct Draw {
    key: Key,
    mat: u32,
    lm: vk::DescriptorSet,
    mesh: u32,
    first_index: u32,
    index_count: u32,
    instance: u32,
    depth: f32,
    casts_shadow: bool,
}

pub(crate) fn cull_mode(two_sided: bool) -> vk::CullModeFlags {
    if two_sided { vk::CullModeFlags::NONE } else { vk::CullModeFlags::BACK }
}

pub(crate) fn front_face(mirrored: bool) -> vk::FrontFace {
    if mirrored { vk::FrontFace::CLOCKWISE } else { vk::FrontFace::COUNTER_CLOCKWISE }
}

pub(crate) fn blend_of(b: Blend) -> u8 {
    match b {
        Blend::Opaque => 0,
        Blend::Masked => 1,
        Blend::Translucent => 2,
        Blend::Additive => 3,
        Blend::Modulate => 4,
    }
}

/// `BOTS_N1_SKIP_FILE` contents: material ids, blend mask, draw range, dump flag, soft edges on, planar PixelDepth.
type SkipCfg = (Vec<u32>, u32, u32, u32, bool, bool, bool);

/// B-327: `BOTS_N1_PIXDEPTH=euclid` starts with PixelDepth as the distance to the eye (the old value).
fn planar_depth_off() -> bool {
    std::env::var("BOTS_N1_PIXDEPTH").is_ok_and(|v| v == "euclid")
}

fn blended(b: u8) -> bool {
    b >= 2
}

/// W2 measurements: draws that couldn't be made as they should be, cumulative since the renderer was made. (Shaders and
/// pipelines are counted by the store: nothing is compiled on the render thread any more.)
#[derive(Default, Clone, Copy)]
pub struct Ctr {
    /// Draws skipped because neither their pipeline nor the stand-in's was ready; frames with at least one.
    pub draws_no_pipe: u64,
    pub partial_frames: u32,
    /// Draws made with the grey stand-in because their shader or pipeline wasn't ready.
    pub fallback_draws: u64,
    /// B-199: bytes copied into GPU buffers / staging by texture and mesh uploads, and their counts.
    pub upload_bytes: u64,
    pub textures_added: u64,
    pub meshes_added: u64,
    /// B-287: what level-change eviction gave back (cumulative): GPU meshes (static and skinned), textures, materials,
    /// light entries, and the bytes of GPU memory the meshes and textures held.
    pub meshes_freed: u64,
    pub skin_meshes_freed: u64,
    pub textures_freed: u64,
    pub materials_freed: u64,
    pub lights_freed: u64,
    pub bytes_freed: u64,
}

/// B-264: per-step timers for a slow frame. `BOTS_N1_RECORD_LOG=<ms>` (`1`: 12 ms) logs a one-line breakdown of
/// any `n1_record` / `Renderer::record` call over that many ms; unset, `lap` is one predictable branch and no clock read.
pub struct Laps {
    on: bool,
    last: std::time::Instant,
    steps: Vec<(&'static str, f32)>,
}

/// The `BOTS_N1_RECORD_LOG` threshold in ms, if set (not `0`).
pub fn record_log_ms() -> Option<f32> {
    static MS: std::sync::OnceLock<Option<f32>> = std::sync::OnceLock::new();
    *MS.get_or_init(|| {
        let v = std::env::var("BOTS_N1_RECORD_LOG").ok()?;
        match v.parse::<f32>() {
            Ok(x) if x == 1.0 => Some(12.0),
            Ok(x) if x > 0.0 => Some(x),
            _ => None,
        }
    })
}

impl Laps {
    pub fn new() -> Self {
        Laps { on: record_log_ms().is_some(), last: std::time::Instant::now(), steps: Vec::new() }
    }
    /// Starts a new frame's breakdown.
    #[inline]
    pub fn begin(&mut self) {
        if self.on {
            self.steps.clear();
            self.last = std::time::Instant::now();
        }
    }
    /// Charges the time since the previous lap (or `begin`) to `name`; repeated names add up.
    #[inline]
    pub fn lap(&mut self, name: &'static str) {
        if self.on {
            let now = std::time::Instant::now();
            let ms = now.duration_since(self.last).as_secs_f32() * 1000.0;
            self.last = now;
            match self.steps.iter_mut().find(|s| s.0 == name) {
                Some(s) => s.1 += ms,
                None => self.steps.push((name, ms)),
            }
        }
    }
    /// One line, steps of at least 0.3 ms only, when `total_ms` is over the threshold.
    pub fn report(&self, who: &str, total_ms: f32, extra: &str) {
        if let Some(th) = record_log_ms().filter(|&t| self.on && total_ms > t) {
            let _ = th;
            let mut line = format!("n1ffi: record-log {who} {total_ms:.1} ms {extra}:");
            for (n, ms) in &self.steps {
                if *ms >= 0.3 {
                    line += &format!(" {n}={ms:.1}");
                }
            }
            eprintln!("{line}");
        }
    }
}

impl Default for Laps {
    fn default() -> Self {
        Self::new()
    }
}

pub struct Renderer {
    pub laps: Laps,
    pub ctr: Ctr,
    _instance: ash::Instance,
    device: ash::Device,
    allocator: Option<Allocator>,
    color_format: vk::Format,
    encode_srgb: bool,
    pub hdr_output: bool,
    pub hdr_settings: crate::N1Hdr,
    /// B-054: the anti-aliasing filter (`aa::Mode::from_setting`) and the sharpening strength, 0 to 1.
    pub aa_mode: u32,
    pub aa_sharpen: f32,
    aa: Option<aa::Aa>,
    aa_logged: aa::Plan,
    /// The player's settings as the last frame applied them (`n1_applied`, the host's startup summary).
    pub applied: crate::N1Applied,
    pub knobs: Knobs,
    set0_layout: vk::DescriptorSetLayout,
    lm_layout: vk::DescriptorSetLayout,
    pub store: Arc<Store>,
    /// Scene pipelines the store has finished (a lock-free copy of its table).
    ready: HashMap<SceneKey, vk::Pipeline>,
    unresolved: Vec<u32>,
    /// Materials the resolver released (`Backend::remove_material`): (serial of their last possible use, id). An entry
    /// is reused, set and parameter buffer included, once that serial has completed.
    free_mats: Vec<(u64, u32)>,
    /// B-228 decal geometry: meshes, vertex-light ranges and light entries given back (`free_decal`), each with the
    /// serial of its last possible use; reused once that serial has completed.
    free_meshes: MeshSlots,
    free_words: Vec<(u64, u32, u32)>,
    free_lights: Vec<(u64, u32)>,
    /// B-287: texture and skinned-mesh slots given back by eviction, each with the serial of its last possible use.
    free_tex: Vec<(u64, u32)>,
    free_skin: Vec<(u64, u32)>,
    /// B-287: light-map descriptor sets of evicted lights, reused by `lm_set` once the GPU is done with them.
    free_lm: Vec<(u64, vk::DescriptorSet)>,
    /// Light-word ranges (word offsets) rewritten in place by a reused vertex-light range, copied by `sync_light`.
    light_patches: Vec<(usize, usize)>,
    /// Newest host submission known complete (from `retire`).
    completed: u64,
    miss_logged: HashSet<SceneKey>,
    dyn_cull: bool,
    post_layout: vk::DescriptorSetLayout,
    post_pipe_layout: vk::PipelineLayout,
    post_module: vk::ShaderModule,
    /// B-332: on `split_entries` GPUs, the post module's words and a module per entry point.
    post_words: Vec<u32>,
    post_split: HashMap<&'static str, vk::ShaderModule>,
    /// Same-frame A/B feature `post`: the previous post.wgsl (`post_legacy.wgsl`) as its own module, its pipelines and entry modules.
    post_leg: Option<(vk::ShaderModule, Vec<u32>)>,
    post_split_leg: HashMap<&'static str, vk::ShaderModule>,
    post_pipes: HashMap<(&'static str, i32, bool), vk::Pipeline>,
    /// B-266: post-material textures by path: (texture id, takes Xenos's gamma curve in the shader).
    post_tex: HashMap<String, (u32, bool)>,
    /// B-292: the damage render target's picture (the host reads the game's `DamageEffectTexture` back): texture id,
    /// plus slots given up that the GPU may still read (freed when their upload is done).
    damage_tex: Option<u32>,
    damage_old: Vec<u32>,
    /// B-266: the entry points recorded last frame (logged when the set changes).
    post_mats_last: Vec<&'static str>,
    /// B-267: a wall clock for post materials that animate while the game is paused (the death screen).
    post_real0: std::time::Instant,
    pub pipe_pending: u32,
    material_samplers: [(f32, vk::Sampler); ANISO_OPTIONS.len()],
    lm_sampler: vk::Sampler,
    post_sampler: vk::Sampler,
    pools: Vec<vk::DescriptorPool>,
    textures: Vec<Tex>,
    meshes: Vec<GpuMesh>,
    mesh_info: Vec<MeshInfo>,
    skin_meshes: Vec<GpuMesh>,
    pub materials: Vec<MatInfo>,
    lights: Vec<LightInfo>,
    cached_shadows: HashMap<u32, CachedShadows>,
    default_lm: vk::DescriptorSet,
    grey_mat: u32,
    light_cpu: Vec<u32>,
    light: Buf,
    light_dirty_from: usize,
    /// B-264: serial of the submission holding the last GPU copy that grew the light buffer; patches wait until it completes.
    light_copy_serial: u64,
    slots: Vec<Slot>,
    hdr: Option<Rt>,
    samples: vk::SampleCountFlags,
    msaa: Option<[Rt; 2]>,
    bloom: Option<[Rt; 3]>,
    /// #56: the pause backdrop's blur, at the bloom targets' size; it keeps its picture between frames (`pause`).
    pause_rt: Option<Rt>,
    pause: crate::pause::PauseCache,
    /// B-313: the god-rays texture, 128x128 like the port's (`GOD_GRID` in post.wgsl), whatever the render size.
    god: Option<Rt>,
    /// 128x128 godrays prepass, along with its independently sized depth attachment.
    god_mask: Option<Rt>,
    god_depth: Option<Rt>,
    god_coverage: god_mask::Coverage,
    god_draws: Vec<(Draw, bool)>,
    /// `god_draws` batched for the mask pass (`god_mask::batch`): (draw, writes sky, instance count).
    god_batches: Vec<(Draw, bool, u32)>,
    /// W4: the graded scene (full res), when the level's MaterialEffect grade isn't the identity.
    graded: Option<Rt>,
    /// Snapshot of HDR scene color for distortion and for translucent materials that read DestColor.
    destc: Option<Rt>,
    distortion: Option<Rt>,
    depth: Option<Rt>,
    ao_targets: Option<[Rt; 2]>,
    /// Latches the first AO setup failure so the rest of the session renders without AO (see `ao::AoGate`).
    ao_gate: ao::AoGate,
    /// Near plane of the frame's reverse-Z projection (the post chain linearises depth with it).
    pub near: f32,
    pending: Vec<Upload>,
    deferred: Vec<(u64, Garbage)>,
    last_serial: u64,
    bc_ok: [bool; 4],
    pub unsupported_textures: u32,
    /// BC textures decoded on the CPU because the GPU has no BC formats (bcdec.rs).
    pub decoded_textures: u32,
    pub shader_errors: u32,
    pub stats: FrameStats,
    pub lighting: Lighting,
    t_start: std::time::Instant,
    /// The game's world time (n1_set_time), when the host gives it.
    pub world_time: Option<f32>,
    /// B-240: the view's screen fade (n1_set_fade): out = pow(saturate(c * scale), 1 / 2.2) + overlay, as the port's
    /// composite applies it. Identity until the host sets it.
    pub fade: [[f32; 3]; 2],
    /// B-446: the game's display gamma (n1_set_display_gamma), applied by the composite.
    pub display_gamma: f32,
    /// `n1_set_debug_bits` (debug A/B switches; 0 normally).
    pub debug_bits: u32,
    /// B-327: `BOTS_N1_SOFTALPHA=0` gives hard edges. These shaders still need the depth bound read-only.
    soft_alpha: bool,
    /// B-327 run-time A/B (skip file `soft=` / `pixdepth=`): soft edges on, PixelDepth planar.
    dbg_soft: bool,
    dbg_planar: bool,
    /// B-244: debug bit 1's one-shot log has been written for the current setting.
    dyn_logged: bool,
    // per frame
    /// The scene's instances (one per `spheres` entry), then the god-ray mask's batched copies (`god_mask::batch`).
    gpu_insts: Vec<GpuInstance>,
    motion_objects: Vec<Option<(motion::Key, motion::Pose)>>,
    motion: motion::MotionBlur,
    spheres: Vec<([f32; 3], f32)>,
    inst_env: Vec<u32>,
    inst_receiver: Vec<u32>,
    /// B-277(e): per instance, draw the enemy outline.
    inst_outline: Vec<bool>,
    outline: Option<outline::Outline>,
    outline_mask: Option<Rt>,
    draws: Vec<Draw>,
    pg: pgpu::PGpu,
    /// B-189: light-environment shadow maps and their depth pipelines.
    shadows: shadow::Shadows,
    /// G6: per-pass GPU timestamps, BOTS_N1_GPU_PROF=1 (`vkr/gprof.rs`).
    gprof: Option<gprof::GpuProf>,
    tg: tgpu::TGpu,
    /// Same-frame A/B (`BOTS_N1_AB`, `crate::ab`); `None` normally.
    ab: Option<ab::AbState>,
    /// The next `record`'s particles (set by the host wrapper, used once).
    pub pframe: crate::particles::PFrame,
    /// The next `record`'s trees (set by the host wrapper, used once).
    pub tframe: crate::trees::TFrame,
}

const POOL_SETS: u32 = 1024;

fn vk_format(f: TexFormat, srgb: bool) -> vk::Format {
    match (f, srgb) {
        (TexFormat::Bc1, false) => vk::Format::BC1_RGBA_UNORM_BLOCK,
        (TexFormat::Bc1, true) => vk::Format::BC1_RGBA_SRGB_BLOCK,
        (TexFormat::Bc2, false) => vk::Format::BC2_UNORM_BLOCK,
        (TexFormat::Bc2, true) => vk::Format::BC2_SRGB_BLOCK,
        (TexFormat::Bc3, false) => vk::Format::BC3_UNORM_BLOCK,
        (TexFormat::Bc3, true) => vk::Format::BC3_SRGB_BLOCK,
        (TexFormat::Bc5, _) => vk::Format::BC5_UNORM_BLOCK,
        (TexFormat::R8 | TexFormat::Bgra8, false) => vk::Format::B8G8R8A8_UNORM,
        (TexFormat::R8 | TexFormat::Bgra8, true) => vk::Format::B8G8R8A8_SRGB,
    }
}

pub fn is_srgb(f: vk::Format) -> bool {
    matches!(
        f,
        vk::Format::R8G8B8A8_SRGB
            | vk::Format::B8G8R8A8_SRGB
            | vk::Format::A8B8G8R8_SRGB_PACK32
            | vk::Format::R8G8B8_SRGB
            | vk::Format::B8G8R8_SRGB
    )
}

fn align(x: u64) -> u64 {
    (x + ALIGN - 1) & !(ALIGN - 1)
}

/// Row-major UE3 matrix * S (swap columns 1 and 2): local UE3 -> world Y-up.
fn swz_model(m: &[f32; 16]) -> [f32; 16] {
    let mut o = *m;
    for r in 0..4 {
        o.swap(r * 4 + 1, r * 4 + 2);
    }
    o
}

/// S * row-major VP (swap rows 1 and 2): world Y-up -> clip.
fn swz_vp(m: &[f32; 16]) -> [f32; 16] {
    let mut o = *m;
    for c in 0..4 {
        o.swap(4 + c, 8 + c);
    }
    o
}

fn srgb_to_linear(c: f32) -> f32 {
    if c <= 0.04045 {
        c / 12.92
    } else {
        ((c + 0.055) / 1.055).powf(2.4)
    }
}

fn layout_barrier(
    image: vk::Image,
    aspect: vk::ImageAspectFlags,
    old: vk::ImageLayout,
    new: vk::ImageLayout,
    src: vk::AccessFlags,
    dst: vk::AccessFlags,
) -> vk::ImageMemoryBarrier<'static> {
    vk::ImageMemoryBarrier::default()
        .src_access_mask(src)
        .dst_access_mask(dst)
        .old_layout(old)
        .new_layout(new)
        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .image(image)
        .subresource_range(vk::ImageSubresourceRange {
            aspect_mask: aspect,
            base_mip_level: 0,
            level_count: 1,
            base_array_layer: 0,
            layer_count: 1,
        })
}

impl Renderer {
    /// Material and particle time: the game's world time when given, else seconds since start.
    pub fn time(&self) -> f32 {
        self.world_time.unwrap_or_else(|| self.t_start.elapsed().as_secs_f32())
    }

    /// # Safety
    /// The handles must be valid and outlive the renderer; the device must have Vulkan 1.3's dynamic rendering.
    pub unsafe fn new(
        ctx: &VkContext,
        color_format: vk::Format,
        cache_dir: Option<std::path::PathBuf>,
    ) -> Result<Self> {
        unsafe { Self::new_with_msaa(ctx, color_format, cache_dir, 1, false) }
    }

    /// The host must enable Vulkan sampleRateShading before requesting SGSSAA.
    pub unsafe fn new_with_msaa(
        ctx: &VkContext,
        color_format: vk::Format,
        cache_dir: Option<std::path::PathBuf>,
        requested_samples: u32,
        sgssaa: bool,
    ) -> Result<Self> {
        unsafe {
            let static_fn = ash::StaticFn {
                get_instance_proc_addr: ctx.get_instance_proc_addr,
            };
            let entry = ash::Entry::from_static_fn(static_fn);
            let instance = ash::Instance::load(entry.static_fn(), ctx.instance);
            let device = ash::Device::load(instance.fp_v1_0(), ctx.device);
            let allocator = Allocator::new(&AllocatorCreateDesc {
                instance: instance.clone(),
                device: device.clone(),
                physical_device: ctx.physical_device,
                debug_settings: Default::default(),
                buffer_device_address: false,
                allocation_sizes: Default::default(),
            })
            .map_err(|e| anyhow!("gpu-allocator: {e}"))?;
            let need = vk::FormatFeatureFlags::SAMPLED_IMAGE
                | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR;
            let ok = |f| {
                instance
                    .get_physical_device_format_properties(ctx.physical_device, f)
                    .optimal_tiling_features
                    .contains(need)
            };
            let bc_ok = [
                ok(vk::Format::BC1_RGBA_SRGB_BLOCK),
                ok(vk::Format::BC2_SRGB_BLOCK),
                ok(vk::Format::BC3_SRGB_BLOCK),
                ok(vk::Format::BC5_UNORM_BLOCK),
            ];
            let b = |binding, ty, stages| {
                vk::DescriptorSetLayoutBinding::default()
                    .binding(binding)
                    .descriptor_type(ty)
                    .descriptor_count(1)
                    .stage_flags(stages)
            };
            let vf = vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT;
            let fr = vk::ShaderStageFlags::FRAGMENT;
            let mut set0 = vec![b(0, vk::DescriptorType::UNIFORM_BUFFER, vf)];
            for k in 1..=7 {
                set0.push(b(k, vk::DescriptorType::STORAGE_BUFFER, vf));
            }
            // B-189: shadow maps (array) and their comparison sampler.
            set0.push(b(8, vk::DescriptorType::SAMPLED_IMAGE, fr));
            set0.push(b(9, vk::DescriptorType::SAMPLER, fr));
            // B-327: the scene depth, for materials with a soft edge (read in the read-only-depth pass).
            set0.push(b(10, vk::DescriptorType::SAMPLED_IMAGE, fr));
            set0.push(b(11, vk::DescriptorType::SAMPLER, fr));
            set0.push(b(12, vk::DescriptorType::SAMPLED_IMAGE, fr)); // DestColor, after ordinary translucency
            let set0_layout = device.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&set0),
                None,
            )?;
            let mut lm = vec![
                b(0, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(1, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(2, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(3, vk::DescriptorType::SAMPLER, fr),
            ];
            lm.extend((4..4 + CACHED_SHADOWS as u32).map(|i| b(i, vk::DescriptorType::SAMPLED_IMAGE, fr)));
            let lm_layout = device.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&lm),
                None,
            )?;
            let post = [
                b(0, vk::DescriptorType::UNIFORM_BUFFER, fr),
                b(1, vk::DescriptorType::SAMPLER, fr),
                b(2, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(3, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(4, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(5, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(6, vk::DescriptorType::SAMPLER, fr),
                b(7, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(8, vk::DescriptorType::SAMPLED_IMAGE, fr),
                b(9, vk::DescriptorType::UNIFORM_BUFFER, fr),
                b(10, vk::DescriptorType::SAMPLED_IMAGE, fr),
            ];
            let post_layout = device.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&post),
                None,
            )?;
            let pl = [post_layout];
            // Same-frame A/B (`ab.rs`): the hooks read a push constant, so the layout carries the range. Off, it doesn't.
            let ab_range = [vk::PushConstantRange { stage_flags: vk::ShaderStageFlags::FRAGMENT, offset: 0, size: 4 }];
            let post_pipe_layout = device.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&pl)
                    .push_constant_ranges(if crate::ab::enabled() { &ab_range } else { &[] }),
                None,
            )?;
            let words = shaders::spirv_caps(&shaders::post_source(), shaders::ab_caps())?;
            let post_module = device
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)?;
            // The material sampler filters anisotropically like the Pre-1.0 renderer, which takes the level from the
            // game's fetch constants (`GAME_MAX_ANISO`); without it, ground seen at a grazing angle picks a blurry mip
            // and smears along the view direction (GitHub #45, #24). Lightmap and post samplers stay trilinear.
            let aniso_override = std::env::var("BOTS_N1_ANISO").ok().filter(|v| v.trim().parse::<f32>().is_ok_and(f32::is_finite));
            let aniso_supported = instance.get_physical_device_features(ctx.physical_device).sampler_anisotropy == vk::TRUE;
            let device_max_aniso = instance.get_physical_device_properties(ctx.physical_device).limits.max_sampler_anisotropy;
            let mk_sampler = |addr, aniso: f32| {
                let mut info = vk::SamplerCreateInfo::default()
                    .mag_filter(vk::Filter::LINEAR)
                    .min_filter(vk::Filter::LINEAR)
                    .mipmap_mode(vk::SamplerMipmapMode::LINEAR)
                    .address_mode_u(addr)
                    .address_mode_v(addr)
                    .address_mode_w(addr)
                    .max_lod(vk::LOD_CLAMP_NONE);
                if aniso > 1.0 {
                    info = info.anisotropy_enable(true).max_anisotropy(aniso);
                }
                device.create_sampler(&info, None)
            };
            // Bind the chosen sampler in each frame's set. Materials can stay bound while frames are in flight.
            let mut material_samplers = [(0.0, vk::Sampler::null()); ANISO_OPTIONS.len()];
            for (slot, option) in material_samplers.iter_mut().zip(ANISO_OPTIONS) {
                let requested = option.to_string();
                let aniso = aniso_level(aniso_override.as_deref().or(Some(&requested)), aniso_supported, device_max_aniso);
                *slot = (aniso, mk_sampler(vk::SamplerAddressMode::REPEAT, aniso)?);
            }
            let lm_sampler = mk_sampler(vk::SamplerAddressMode::CLAMP_TO_EDGE, 0.0)?;
            let post_sampler = mk_sampler(vk::SamplerAddressMode::CLAMP_TO_EDGE, 0.0)?;
            // B-332: one entry point per module on Adreno, and (GitHub #64) on AMD's own drivers without dynamic
            // rendering (`shaders::split_entries`, `split_entries_default`); BOTS_N1_SPLIT_ENTRIES=1/0 forces it.
            let props = instance.get_physical_device_properties(ctx.physical_device);
            let amd_driver = (props.vendor_id == 0x1002 && props.api_version >= vk::API_VERSION_1_2).then(|| {
                let mut driver = vk::PhysicalDeviceDriverProperties::default();
                let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut driver);
                instance.get_physical_device_properties2(ctx.physical_device, &mut p2);
                driver.driver_id
            });
            let dynamic_rendering = props.api_version >= vk::API_VERSION_1_3
                || instance
                    .enumerate_device_extension_properties(ctx.physical_device)
                    .unwrap_or_default()
                    .iter()
                    .any(|e| e.extension_name_as_c_str() == Ok(c"VK_KHR_dynamic_rendering"));
            let split = split_entries_decision(
                props.vendor_id,
                amd_driver,
                dynamic_rendering,
                std::env::var("BOTS_N1_SPLIT_ENTRIES").ok().as_deref(),
                std::env::var("BOTS_N1_SPLIT_ENTRIES_FROM").ok().as_deref(),
            );
            shaders::set_split_decision(split);
            n1log!(
                log::INFO,
                "n1ffi: separate shader modules {} ({}; automatic would be {}: {})",
                if split.on { "on" } else { "off" },
                match split.source {
                    shaders::SplitSource::Auto => "automatic",
                    shaders::SplitSource::Env => "BOTS_N1_SPLIT_ENTRIES in the environment",
                    shaders::SplitSource::Setting => "the launcher setting",
                },
                if split.auto_on { "on" } else { "off" },
                split.auto_reason
            );
            let knobs = Knobs::from_env();
            let pg = pgpu::PGpu::new(&device)?;
            let tg = tgpu::TGpu::new(&device)?;
            // Cull mode and front face per draw need Vulkan 1.3's dynamic state; without it they join the pipeline key.
            let dyn_cull = std::env::var("BOTS_N1_DYN_CULL").map(|v| v != "0").unwrap_or(true)
                && instance.get_physical_device_properties(ctx.physical_device).api_version >= vk::API_VERSION_1_3
                && (instance.fp_v1_0().get_device_proc_addr)(ctx.device, c"vkCmdSetCullMode".as_ptr()).is_some()
                && (instance.fp_v1_0().get_device_proc_addr)(ctx.device, c"vkCmdSetFrontFace".as_ptr()).is_some();
            let samples = match requested_samples {
                2 | 4 => msaa::samples(&instance, ctx.physical_device, requested_samples),
                _ => vk::SampleCountFlags::TYPE_1,
            };
            let sgssaa = sgssaa && samples != vk::SampleCountFlags::TYPE_1;
            if sgssaa {
                eprintln!("[n1] Per-sample shading enabled");
            }
            let store = Store::new(
                device.clone(),
                set0_layout,
                lm_layout,
                pg.pipe_layout,
                // Keep the manifest with the interpolation mode its shaders were built for.
                cache_dir.map(|d| d.join(if sgssaa { "n1-gpu-msaa-full" } else { "n1-gpu" })),
                dyn_cull,
                samples,
                sgssaa,
            )?;
            let mut allocator = allocator;
            let shadows = shadow::Shadows::new(&device, &mut allocator, set0_layout, store.cache, &knobs, false)?;
            let outline = if knobs.outline != 0 {
                Some(outline::Outline::new(&device, set0_layout, store.cache)?)
            } else {
                None
            };
            let god_coverage = god_mask::Coverage::new(&device, set0_layout, store.cache, dyn_cull)?;
            let gprof = gprof::GpuProf::from_env(&instance, &device, ctx.physical_device);
            let post_leg = post_leg_module(&device)?;
            let ab_state = ab::AbState::from_env(&instance, &device, ctx.physical_device);
            let mut r = Self {
                laps: Laps::new(),
                ctr: Ctr::default(),
                _instance: instance,
                device,
                allocator: Some(allocator),
                color_format,
                encode_srgb: !is_srgb(color_format),
                hdr_output: false,
                hdr_settings: crate::N1Hdr::default(),
                aa_mode: 0,
                aa_sharpen: 0.0,
                aa: None,
                aa_logged: aa::Plan::new(aa::Mode::Off, 0.0),
                applied: crate::N1Applied::default(),
                knobs,
                set0_layout,
                lm_layout,
                store,
                ready: HashMap::new(),
                unresolved: Vec::new(),
                free_mats: Vec::new(),
                free_meshes: MeshSlots::default(),
                free_words: Vec::new(),
                free_lights: Vec::new(),
                free_tex: Vec::new(),
                free_skin: Vec::new(),
                free_lm: Vec::new(),
                light_patches: Vec::new(),
                completed: 0,
                miss_logged: HashSet::new(),
                dyn_cull,
                post_layout,
                post_pipe_layout,
                post_module,
                post_words: if shaders::split_entries() { words } else { Vec::new() },
                post_split: HashMap::new(),
                post_leg,
                post_split_leg: HashMap::new(),
                post_pipes: HashMap::new(),
                post_tex: HashMap::new(),
                damage_tex: None,
                damage_old: Vec::new(),
                post_mats_last: Vec::new(),
                post_real0: std::time::Instant::now(),
                pipe_pending: 0,
                material_samplers,
                lm_sampler,
                post_sampler,
                pools: Vec::new(),
                textures: Vec::new(),
                meshes: Vec::new(),
                mesh_info: Vec::new(),
                skin_meshes: Vec::new(),
                materials: Vec::new(),
                lights: Vec::new(),
                default_lm: vk::DescriptorSet::null(),
                grey_mat: NONE,
                cached_shadows: HashMap::new(),
                light_cpu: vec![0, 0, 0],
                light: Buf::null(),
                light_dirty_from: 0,
                light_copy_serial: 0,
                slots: Vec::new(),
                hdr: None,
                samples,
                msaa: None,
                ao_targets: None,
                ao_gate: ao::AoGate::default(),
                bloom: None,
                pause_rt: None,
                pause: Default::default(),
                god: None,
                god_mask: None,
                god_depth: None,
                god_coverage,
                god_draws: Vec::new(),
                god_batches: Vec::new(),
                graded: None,
                destc: None,
                distortion: None,
                near: 5.0,
                depth: None,
                pending: Vec::new(),
                deferred: Vec::new(),
                last_serial: 0,
                bc_ok,
                unsupported_textures: 0,
                decoded_textures: 0,
                shader_errors: 0,
                stats: FrameStats::default(),
                lighting: Lighting::new(),
                t_start: std::time::Instant::now(),
                world_time: None,
                fade: [[1.0; 3], [0.0; 3]],
                display_gamma: crate::light::DEFAULT_DISPLAY_GAMMA,
                debug_bits: 0,
                soft_alpha: !std::env::var("BOTS_N1_SOFTALPHA").is_ok_and(|v| v == "0"),
                dbg_soft: true,
                dbg_planar: !planar_depth_off(),
                dyn_logged: false,
                gpu_insts: Vec::new(),
                motion_objects: Vec::new(),
                motion: motion::MotionBlur::default(),
                spheres: Vec::new(),
                inst_env: Vec::new(),
                inst_receiver: Vec::new(),
                inst_outline: Vec::new(),
                outline,
                outline_mask: None,
                draws: Vec::new(),
                pg,
                shadows,
                gprof,
                ab: ab_state,
                tg,
                tframe: Default::default(),
                pframe: Default::default(),
            };
            r.light = r.buffer(
                4 << 20,
                vk::BufferUsageFlags::STORAGE_BUFFER | vk::BufferUsageFlags::TRANSFER_SRC | vk::BufferUsageFlags::TRANSFER_DST,
                "n1 light",
            )?;
            // Built-in textures: TEX_GREY (sRGB), TEX_NORMAL (flat), TEX_BLACK.
            r.upload_texture(vk::Format::B8G8R8A8_SRGB, 1, 1, &[&[153, 153, 153, 255]])?;
            r.upload_texture(vk::Format::B8G8R8A8_UNORM, 1, 1, &[&[255, 128, 128, 255]])?;
            r.upload_texture(vk::Format::B8G8R8A8_UNORM, 1, 1, &[&[0, 0, 0, 255]])?;
            r.default_lm = r.lm_set([TEX_BLACK; 3], [TEX_BLACK; CACHED_SHADOWS])?;
            // The post pipelines are the same every run: made here (from the pipeline cache when warm), not on the
            // first frame.
            r.post_pipe("fs_grade", HDR_FORMAT)?;
            r.post_pipe("fs_down", HDR_FORMAT)?;
            r.post_pipe("fs_blur", HDR_FORMAT)?;
            r.post_pipe("fs_comp", color_format)?;
            r.post_pipe("fs_copy", color_format)?;
            r.post_pipe("fs_god", HDR_FORMAT)?;
            if distortion::enabled() {
                r.post_pipe("fs_distortion_apply", HDR_FORMAT)?;
            }
            // The post materials' passes too (the damage effect's at the first hit, the gangsta-fire and death ones at
            // their first use): built on the frame that first needs them, they can stall it (a Metal compile under
            // MoltenVK). Each runs as a middle pass (HDR) or the last one (the target's format).
            // BOTS_N1_POST_PREWARM=0 leaves them to their first frame.
            if std::env::var("BOTS_N1_POST_PREWARM").map_or(true, |v| v != "0") {
                r.post_pipe("fs_comp_lin", HDR_FORMAT)?;
                // Motion blur can be turned on while playing.
                r.post_pipe("fs_comp_motion", color_format)?;
                r.post_pipe("fs_comp_lin_motion", HDR_FORMAT)?;
                for k in crate::postmat::Kind::ALL {
                    r.post_pipe(k.fs(), HDR_FORMAT)?;
                    r.post_pipe(k.fs(), color_format)?;
                }
                r.post_pipe("fs_pause_down", HDR_FORMAT)?;
                r.post_pipe("fs_pause_blur", HDR_FORMAT)?;
            }
            // Shader work happens up front: the tree and anti-aliasing pipelines used to be made on the first frame
            // that drew trees / ran the filters (the tree ones with no pipeline cache at all). BOTS_N1_PREWARM_PIPES=0
            // leaves them to that frame again.
            if std::env::var("BOTS_N1_PREWARM_PIPES").map_or(true, |v| v != "0") {
                if let Err(e) = r.tg_make_pipelines() {
                    n1log!(log::WARN, "n1ffi: tree pipelines not prewarmed: {e:#}");
                }
                if let Err(e) = r.aa_prewarm() {
                    n1log!(log::WARN, "n1ffi: anti-aliasing pipelines not prewarmed: {e:#}");
                }
            }
            Ok(r)
        }
    }

    pub fn device(&self) -> &ash::Device {
        &self.device
    }

    fn buffer(&mut self, size: u64, usage: vk::BufferUsageFlags, name: &str) -> Result<Buf> {
        self.buffer_in(size, usage, name, MemoryLocation::CpuToGpu)
    }

    fn buffer_in(&mut self, size: u64, usage: vk::BufferUsageFlags, name: &str, location: MemoryLocation) -> Result<Buf> {
        unsafe {
            let size = size.max(16);
            let buffer = self.device.create_buffer(
                &vk::BufferCreateInfo::default().size(size).usage(usage),
                None,
            )?;
            let requirements = self.device.get_buffer_memory_requirements(buffer);
            let alloc = self
                .allocator
                .as_mut()
                .unwrap()
                .allocate(&AllocationCreateDesc {
                    name,
                    requirements,
                    location,
                    linear: true,
                    allocation_scheme: AllocationScheme::GpuAllocatorManaged,
                })
                .map_err(|e| anyhow!("allocate {name} ({size} bytes): {e}"))?;
            self.device
                .bind_buffer_memory(buffer, alloc.memory(), alloc.offset())?;
            Ok(Buf {
                buffer,
                alloc: Some(alloc),
                cap: size,
            })
        }
    }

    fn defer_at(&mut self, serial: u64, g: Garbage) {
        self.deferred.push((serial, g));
    }

    fn defer(&mut self, g: Garbage) {
        // Freed once the host reports the submission after the last one we recorded into as complete.
        self.deferred.push((self.last_serial + 1, g));
    }

    fn free(&mut self, g: Garbage) {
        unsafe {
            match g {
                Garbage::Buffer(mut b) => {
                    self.device.destroy_buffer(b.buffer, None);
                    if let Some(a) = b.alloc.take() {
                        let _ = self.allocator.as_mut().unwrap().free(a);
                    }
                }
                Garbage::Image(image, view, a) => {
                    self.device.destroy_image_view(view, None);
                    self.device.destroy_image(image, None);
                    let _ = self.allocator.as_mut().unwrap().free(a);
                }
                Garbage::Atlas(image, views, a) => {
                    for v in views {
                        self.device.destroy_image_view(v, None);
                    }
                    self.device.destroy_image(image, None);
                    let _ = self.allocator.as_mut().unwrap().free(a);
                }
            }
        }
    }

    /// Frees what the GPU is done with: everything deferred at or before `completed`.
    pub fn retire(&mut self, completed: u64) {
        self.completed = self.completed.max(completed);
        let (done, keep): (Vec<_>, Vec<_>) = std::mem::take(&mut self.deferred)
            .into_iter()
            .partition(|(s, _)| *s <= completed);
        self.deferred = keep;
        // B-287: a level change's eviction gives back thousands of buffers and images at once. The destroys are spread
        // over frames (BOTS_N1_FREE_MS per call, at least 16 each, default 1.5 ms) so no frame pays for all of them.
        let t0 = std::time::Instant::now();
        let budget = self.knobs.free_budget;
        let mut it = done.into_iter();
        let mut n = 0usize;
        for (s, g) in it.by_ref() {
            self.free(g);
            n += 1;
            if n >= 16 && n % 8 == 0 && t0.elapsed() > budget {
                let _ = s;
                break;
            }
        }
        // Still queued for the next call (their serial has completed, so they free first then).
        self.deferred.extend(it);
    }

    /// A descriptor set from the shared pools (a new pool when the current one is exhausted).
    fn alloc_set(&mut self, layout: vk::DescriptorSetLayout) -> Result<vk::DescriptorSet> {
        unsafe {
            let layouts = [layout];
            if let Some(&p) = self.pools.last() {
                match self.device.allocate_descriptor_sets(
                    &vk::DescriptorSetAllocateInfo::default()
                        .descriptor_pool(p)
                        .set_layouts(&layouts),
                ) {
                    Ok(s) => return Ok(s[0]),
                    Err(vk::Result::ERROR_OUT_OF_POOL_MEMORY)
                    | Err(vk::Result::ERROR_FRAGMENTED_POOL) => {}
                    Err(e) => return Err(e.into()),
                }
            }
            let sizes = [
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::SAMPLER,
                    descriptor_count: POOL_SETS * 2,
                },
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::SAMPLED_IMAGE,
                    descriptor_count: POOL_SETS * 8,
                },
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::UNIFORM_BUFFER,
                    descriptor_count: POOL_SETS * 2,
                },
                vk::DescriptorPoolSize {
                    ty: vk::DescriptorType::STORAGE_BUFFER,
                    descriptor_count: 256,
                },
            ];
            let p = self.device.create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(POOL_SETS)
                    .pool_sizes(&sizes),
                None,
            )?;
            self.pools.push(p);
            Ok(self.device.allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(p)
                    .set_layouts(&layouts),
            )?[0])
        }
    }

    fn image(
        &mut self,
        format: vk::Format,
        width: u32,
        height: u32,
        mips: u32,
        samples: vk::SampleCountFlags,
        usage: vk::ImageUsageFlags,
        aspect: vk::ImageAspectFlags,
        name: &str,
    ) -> Result<(vk::Image, vk::ImageView, Allocation)> {
        unsafe {
            let image = self.device.create_image(
                &vk::ImageCreateInfo::default()
                    .image_type(vk::ImageType::TYPE_2D)
                    .format(format)
                    .extent(vk::Extent3D {
                        width,
                        height,
                        depth: 1,
                    })
                    .mip_levels(mips)
                    .array_layers(1)
                    .samples(samples)
                    .tiling(vk::ImageTiling::OPTIMAL)
                    .usage(usage),
                None,
            )?;
            let requirements = self.device.get_image_memory_requirements(image);
            let alloc = self
                .allocator
                .as_mut()
                .unwrap()
                .allocate(&AllocationCreateDesc {
                    name,
                    requirements,
                    location: MemoryLocation::GpuOnly,
                    linear: false,
                    allocation_scheme: AllocationScheme::GpuAllocatorManaged,
                })
                .map_err(|e| {
                    self.device.destroy_image(image, None);
                    anyhow!("allocate {name}: {e}")
                })?;
            let view = self.device.bind_image_memory(image, alloc.memory(), alloc.offset()).and_then(|()| {
                self.device.create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(image)
                        .view_type(vk::ImageViewType::TYPE_2D)
                        .format(format)
                        .subresource_range(vk::ImageSubresourceRange {
                            aspect_mask: aspect,
                            base_mip_level: 0,
                            level_count: mips,
                            base_array_layer: 0,
                            layer_count: 1,
                        }),
                    None,
                )
            });
            let view = match view {
                Ok(view) => view,
                Err(e) => {
                    self.device.destroy_image(image, None);
                    let _ = self.allocator.as_mut().unwrap().free(alloc);
                    return Err(e.into());
                }
            };
            Ok((image, view, alloc))
        }
    }

    fn upload_texture(
        &mut self,
        format: vk::Format,
        width: u32,
        height: u32,
        mips: &[&[u8]],
    ) -> Result<u32> {
        // A copy that reads past its staging data is a GPU page fault (a TDR on Windows): upload only the mips whose
        // data is complete, and refuse a texture whose top mip is short (the caller falls back to grey).
        let (bw, bb) = match format {
            vk::Format::BC1_RGBA_UNORM_BLOCK | vk::Format::BC1_RGBA_SRGB_BLOCK => (4u64, 8u64),
            vk::Format::BC2_UNORM_BLOCK
            | vk::Format::BC2_SRGB_BLOCK
            | vk::Format::BC3_UNORM_BLOCK
            | vk::Format::BC3_SRGB_BLOCK
            | vk::Format::BC5_UNORM_BLOCK => (4, 16),
            vk::Format::R8G8_UNORM => (1, 2),
            vk::Format::R8_UNORM => (1, 1),
            _ => (1, 4),
        };
        let complete = mips
            .iter()
            .enumerate()
            .take_while(|(i, m)| {
                let (w, h) = (((width >> i).max(1)) as u64, ((height >> i).max(1)) as u64);
                m.len() as u64 >= w.div_ceil(bw) * h.div_ceil(bw) * bb
            })
            .count();
        if complete == 0 || width == 0 || height == 0 {
            bail!("texture {width}x{height} {format:?}: top mip data short");
        }
        let mips = &mips[..complete];
        let total: usize = mips.iter().map(|m| m.len()).sum();
        self.ctr.upload_bytes += total as u64;
        self.ctr.textures_added += 1;
        let mut staging = self.buffer(
            total as u64,
            vk::BufferUsageFlags::TRANSFER_SRC,
            "n1 staging",
        )?;
        let mut regions = Vec::new();
        let mut off = 0usize;
        {
            let dst = staging.bytes();
            for (i, m) in mips.iter().enumerate() {
                dst[off..off + m.len()].copy_from_slice(m);
                let (w, h) = ((width >> i).max(1), (height >> i).max(1));
                regions.push(
                    vk::BufferImageCopy::default()
                        .buffer_offset(off as u64)
                        .image_subresource(vk::ImageSubresourceLayers {
                            aspect_mask: vk::ImageAspectFlags::COLOR,
                            mip_level: i as u32,
                            base_array_layer: 0,
                            layer_count: 1,
                        })
                        .image_extent(vk::Extent3D {
                            width: w,
                            height: h,
                            depth: 1,
                        }),
                );
                off += m.len();
            }
        }
        let mip_count = mips.len().max(1) as u32;
        let (image, view, alloc) = self.image(
            format,
            width,
            height,
            mip_count,
            vk::SampleCountFlags::TYPE_1,
            vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST,
            vk::ImageAspectFlags::COLOR,
            "n1 texture",
        )?;
        let tex = Tex {
            image,
            view,
            alloc: Some(alloc),
            bc5: format == vk::Format::BC5_UNORM_BLOCK,
            gamma: false,
            clamp: 0,
        };
        self.pending.push(Upload {
            staging,
            image,
            regions,
            mips: mip_count,
        });
        // B-287: a slot evicted at a level change, once the GPU is done with its old image.
        let done = self.completed;
        if let Some(k) = self.free_tex.iter().position(|&(s, _)| s <= done) {
            let (_, id) = self.free_tex.swap_remove(k);
            self.textures[id as usize] = tex;
            return Ok(id);
        }
        self.textures.push(tex);
        Ok(self.textures.len() as u32 - 1)
    }

    /// B-266: a post-material texture the host loaded (`n1_record` pumps them in). Colour textures that the game
    /// fetches with gamma are uploaded raw and decoded with Xenos's curve in `post.wgsl` (`xe_pwl_raw`).
    pub fn post_tex_add(&mut self, name: &str, t: &assetdb::TextureAsset) -> Result<()> {
        if self.post_tex.contains_key(name) {
            return Ok(());
        }
        let mips: Vec<&[u8]> = t.mips.iter().map(|x| x.as_slice()).collect();
        let pwl = t.srgb && !t.normal;
        let id = self.try_add_texture(&crate::particles::tex_desc(t, &mips, true))?;
        self.post_tex.insert(name.to_string(), (id, pwl));
        Ok(())
    }

    /// B-292: the picture of the game's `DamageEffectTexture` (hit-direction marks), BGRA8 in the guest's channel order,
    /// `w` x `h`. `None` clears it (no hit showing). The old image is given back once the GPU is done with it.
    pub fn damage_tex_set(&mut self, picture: Option<(u32, u32, &[u8])>) {
        if let Some(id) = self.damage_tex.take() {
            self.damage_old.push(id);
        }
        if let Some((w, h, bgra)) = picture {
            let mips = [bgra];
            let desc = scenekit::TextureDesc {
                format: scenekit::TexFormat::Bgra8,
                srgb: false,
                width: w,
                height: h,
                mips: &mips,
                normal: false,
                gamma: false,
                clamp: 0,
            };
            match self.try_add_texture(&desc) {
                Ok(id) => self.damage_tex = Some(id),
                Err(e) => n1log!(log::WARN, "n1ffi: damage texture {w}x{h}: {e:#}"),
            }
        }
        let old = std::mem::take(&mut self.damage_old);
        self.damage_old = old.into_iter().filter(|&id| !self.free_texture(id)).collect();
    }

    /// B-266: the frame's post-material passes whose textures are loaded: (entry point, params, textures, pwl flags).
    fn post_mat_passes(&self) -> Vec<(&'static str, [f32; 4], [u32; 2], [bool; 2])> {
        let mut v = Vec::new();
        for e in self.lighting.post.mats.iter() {
            let mut ids = [TEX_BLACK; 2];
            let mut pwl = [false; 2];
            let mut ready = true;
            for (k, t) in e.kind.textures().iter().enumerate() {
                if t.is_empty() {
                    continue;
                }
                match self.post_tex.get(*t) {
                    Some(&(id, g)) => (ids[k], pwl[k]) = (id, g),
                    None => ready = false,
                }
            }
            if e.kind == crate::postmat::Kind::Damage {
                // The hit picture is the second texture. The game's fetch has no gamma flag, so the stored bytes are read as they are.
                if let Some(id) = self.damage_tex {
                    (ids[1], pwl[1]) = (id, false);
                } else if e.params[0] <= 0.0 {
                    continue; // no critical-health fade and no hit showing: nothing to draw
                } else {
                    ready = true; // the fade alone needs no ramp
                }
            }
            if ready && v.len() < POST_MATS {
                v.push((e.kind.fs(), e.params, ids, pwl));
            }
        }
        v
    }

    fn tex_view(&self, id: u32, fallback: u32) -> vk::ImageView {
        // A freed slot (B-287) has a null view: the fallback stands in.
        self.textures
            .get(id as usize)
            .filter(|t| t.view != vk::ImageView::null())
            .or_else(|| self.textures.get(fallback as usize))
            .map(|t| t.view)
            .unwrap()
    }

    /// Reach bits of an instance's cached-shadow slots (`cached_shadow.y` bits 8-15): set when the slot's light sphere
    /// can touch the instance's bounding sphere (`centre` Y-up, `radius`). The shader skips a clear slot; outside a light's
    /// radius its diffuse and specular terms are exactly zero, so skipping it changes no pixel.
    fn cached_reach(&self, ids: [u32; 2], centre: [f32; 3], radius: f32) -> u32 {
        let dynl = &self.lighting.dyn_frame.lights;
        let mut reach = 0;
        for slot in 0..CACHED_SHADOWS {
            let id = ids[slot / 4].to_le_bytes()[slot % 4] as usize;
            if id == 0xff {
                continue;
            }
            let l = if id < dynl.len() { dynl.get(id) } else { self.lighting.extra_lights.get(id - dynl.len()) };
            if l.is_none_or(|l| light_reaches(l, centre, radius)) {
                reach |= 1 << slot;
            }
        }
        reach
    }

    fn lm_set(&mut self, tex: [u32; 3], masks: [u32; CACHED_SHADOWS]) -> Result<vk::DescriptorSet> {
        let done = self.completed;
        let set = match self.free_lm.iter().position(|&(s, _)| s <= done) {
            Some(k) => self.free_lm.swap_remove(k).1,
            None => self.alloc_set(self.lm_layout)?,
        };
        let ii: Vec<[vk::DescriptorImageInfo; 1]> = tex.into_iter().chain(masks)
            .map(|t| {
                [vk::DescriptorImageInfo {
                    sampler: vk::Sampler::null(),
                    image_view: self.tex_view(t, TEX_BLACK),
                    image_layout: vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                }]
            })
            .collect();
        let si = [vk::DescriptorImageInfo {
            sampler: self.lm_sampler,
            image_view: vk::ImageView::null(),
            image_layout: vk::ImageLayout::UNDEFINED,
        }];
        let mut writes: Vec<vk::WriteDescriptorSet> = (0..ii.len())
            .map(|k| {
                vk::WriteDescriptorSet::default()
                    .dst_set(set)
                    .dst_binding((k + usize::from(k >= 3)) as u32)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&ii[k])
            })
            .collect();
        writes.push(
            vk::WriteDescriptorSet::default()
                .dst_set(set)
                .dst_binding(3)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .image_info(&si),
        );
        unsafe { self.device.update_descriptor_sets(&writes, &[]) };
        Ok(set)
    }

    fn mat_layout(&mut self, ntex: usize) -> Result<(vk::DescriptorSetLayout, vk::PipelineLayout)> {
        self.store.mat_layout(ntex)
    }

    fn shader_flags(&self, def: &MatDef, blend: Blend) -> ShaderFlags {
        let f = self.knobs.features;
        ShaderFlags {
            lm: f & 1 != 0,
            nmap: f & 2 != 0,
            spec: f & 4 != 0,
            fog: f & 8 != 0,
            dynl: f & 16 != 0,
            lm_pwl: scenekit::lm_pwl(),
            fog_mode: crate::plan::fog_mode(blend),
            ..ShaderFlags::new(
                blend == Blend::Masked,
                def.lighting == "MLM_Unlit",
                blend.blended(),
                (def.clip.max(0.0) * 1000.0) as u32,
            )
        }
    }

    fn try_add_material(&mut self, m: &MaterialDesc) -> Result<u32> {
        // No material graph: sample the diffuse texture (or a flat grey), as the old path did.
        let fallback;
        let (def, textures): (&MatDef, Vec<u32>) = match m.def {
            Some(d) => (d, m.textures.to_vec()),
            None => {
                fallback = if m.texture != NONE {
                    MatDef {
                        textures: vec![TexRef {
                            path: String::new(),
                            normal: false,
                        }],
                        nodes: vec![
                            Node::Tex { tex: 0, uv: None },
                            Node::Mask {
                                x: 0,
                                m: [false, false, false, true],
                            },
                        ],
                        diffuse: Some(0),
                        opacity: Some(1),
                        opacity_mask: Some(1),
                        clip: 0.33,
                        ..Default::default()
                    }
                } else {
                    MatDef {
                        diffuse_const: Some([0.6, 0.6, 0.6, 1.0]),
                        ..Default::default()
                    }
                };
                let t = if m.texture != NONE { vec![m.texture] } else { vec![] };
                (&fallback, t)
            }
        };
        let is_bc5 = |k: usize| {
            textures
                .get(k)
                .and_then(|&t| self.textures.get(t as usize))
                .is_some_and(|t| t.bc5)
        };
        // A BC5 normal map without UnpackMin/Max still needs X and Y in [-1, 1].
        let unpack: Vec<Option<([f32; 3], [f32; 3])>> = (0..def.textures.len())
            .map(|k| {
                m.unpack
                    .get(k)
                    .copied()
                    .flatten()
                    .or_else(|| is_bc5(k).then_some(([-1.0; 3], [1.0; 3])))
            })
            .collect();
        // BC5 normal maps (characters, weapons) hold X and Y only: rebuild Z as UE3 does.
        let recon_z: Vec<bool> = (0..def.textures.len()).map(is_bc5).collect();
        // B-235: textures uploaded raw for the gamma fetch take the PWL curve.
        let gamma: Vec<bool> = (0..def.textures.len())
            .map(|k| textures.get(k).and_then(|&t| self.textures.get(t as usize)).is_some_and(|t| t.gamma))
            .collect();
        // B-324: textures whose UE3 addressing is clamp (the sampler repeats).
        let clamp: Vec<u8> = (0..def.textures.len())
            .map(|k| textures.get(k).and_then(|&t| self.textures.get(t as usize)).map_or(0, |t| t.clamp))
            .collect();
        let c = matdef::codegen::compile_addr(def, &unpack, &recon_z, &gamma, &clamp);
        let fl = self.shader_flags(def, m.blend);
        let skey = crate::plan::fnv(format!("{fl:?}|{}", c.key).as_bytes());
        // The shader is built by the startup step or a worker, never here: if it isn't ready the material is drawn
        // with the grey stand-in until it is.
        let blend = blend_of(m.blend);
        let shader = match self.store.module_lookup(skey) {
            Some(id) => {
                // B-199: materials arrive with the level preload, before anything draws them; have the static-mesh
                // pipeline built now too (a worker, not urgent), so the first draw does not wait on the stand-in.
                let cull = if self.dyn_cull { 0 } else { m.two_sided as u8 };
                for &masks in crate::precompile::static_light_variants(false) {
                    self.store.prewarm_scene_pipe(SceneKey {
                        shader: id, blend, depth_read_only: crate::store::scene_depth_read_only(c.soft, blend), skin: false, cull,
                        masks, distortion: false, velocity: false, god_mask: None,
                    });
                }
                id
            }
            None => {
                let after = vec![(blend, false)];
                self.store.want_scene_shader(skey, c.clone(), fl, after);
                NO_SHADER
            }
        };
        let (sl, _) = self.mat_layout(c.ntex)?;
        let mut params = c.params.clone();
        if params.is_empty() {
            params.push([0.0; 4]);
        }
        let pb: &[u8] = bytemuck::cast_slice(&params);
        // A released material whose last use has completed, with the same set layout and room for the parameters:
        // rewrite it in place (run-time material variants come and go all the time: a tracer's per shot).
        let completed = self.completed;
        let reuse = self.free_mats.iter().position(|&(s, id)| {
            let m = &self.materials[id as usize];
            s <= completed && m.ntex == c.ntex && m._params.cap >= pb.len() as u64
        });
        let (id, set, pbuf) = match reuse {
            Some(k) => {
                let (_, id) = self.free_mats.swap_remove(k);
                let m = &mut self.materials[id as usize];
                m._params.bytes()[..pb.len()].copy_from_slice(pb);
                (id, m.set, m._params.buffer)
            }
            None => {
                let mut pbuf = self.buffer(
                    pb.len() as u64,
                    vk::BufferUsageFlags::UNIFORM_BUFFER,
                    "n1 material params",
                )?;
                pbuf.bytes()[..pb.len()].copy_from_slice(pb);
                let set = self.alloc_set(sl)?;
                let b = pbuf.buffer;
                self.materials.push(MatInfo {
                    shader: NO_SHADER,
                    skey: 0,
                    set,
                    _params: pbuf,
                    ntex: c.ntex,
                    blend: m.blend,
                    two_sided: m.two_sided,
                    casts_god_rays: m.casts_god_rays,
                    soft: c.soft,
                    dest: c.dest,
                    distortion: c.distortion,
                });
                (self.materials.len() as u32 - 1, set, b)
            }
        };
        let bi = [vk::DescriptorBufferInfo {
            buffer: pbuf,
            offset: 0,
            range: pb.len() as u64,
        }];
        let ii: Vec<[vk::DescriptorImageInfo; 1]> = def
            .textures
            .iter()
            .enumerate()
            .map(|(k, tr)| {
                let fb = if tr.normal { TEX_NORMAL } else { TEX_GREY };
                let id = textures.get(k).copied().unwrap_or(NONE);
                [vk::DescriptorImageInfo {
                    sampler: vk::Sampler::null(),
                    image_view: if id == NONE {
                        self.tex_view(fb, fb)
                    } else {
                        self.tex_view(id, fb)
                    },
                    image_layout: vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                }]
            })
            .collect();
        let mut writes = vec![
            vk::WriteDescriptorSet::default()
                .dst_set(set)
                .dst_binding(1)
                .descriptor_type(vk::DescriptorType::UNIFORM_BUFFER)
                .buffer_info(&bi),
        ];
        for (k, info) in ii.iter().enumerate() {
            writes.push(
                vk::WriteDescriptorSet::default()
                    .dst_set(set)
                    .dst_binding(2 + k as u32)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(info),
            );
        }
        unsafe { self.device.update_descriptor_sets(&writes, &[]) };
        if shader == NO_SHADER && !self.unresolved.contains(&id) {
            self.unresolved.push(id);
            if self.store.log_misses {
                eprintln!("n1ffi: material #{id} needs shader {skey:016x} ({} params)", c.params.len());
            }
        }
        let mi = &mut self.materials[id as usize];
        mi.shader = shader;
        mi.skey = skey;
        mi.blend = m.blend;
        mi.two_sided = m.two_sided;
        mi.casts_god_rays = m.casts_god_rays;
        mi.soft = c.soft;
        mi.dest = c.dest;
        mi.distortion = c.distortion;
        Ok(id)
    }

    /// The post module for one entry point (B-332: its own copy on `split_entries` GPUs).
    fn post_stage(&mut self, entry: &'static str, leg: bool) -> Result<vk::ShaderModule> {
        let split = if leg { &self.post_split_leg } else { &self.post_split };
        if let Some(&m) = split.get(entry) {
            return Ok(m);
        }
        let (module, words) = match (&self.post_leg, leg) {
            (Some((m, w)), true) => (*m, w.as_slice()),
            _ => (self.post_module, self.post_words.as_slice()),
        };
        let (m, own) = unsafe { shaders::stage_module(&self.device, module, words, entry)? };
        if let Some(own) = own {
            if leg { self.post_split_leg.insert(entry, own) } else { self.post_split.insert(entry, own) };
        }
        Ok(m)
    }

    fn post_pipe(&mut self, fs: &'static str, out: vk::Format) -> Result<vk::Pipeline> {
        self.post_pipe_v(fs, out, false)
    }

    /// Every post pipeline a frame can use, from the shipping post module or (`leg`) the previous one. `motion`: this frame
    /// blurs, so it takes the composites with the motion blur code (the previous module has none).
    fn post_set(&mut self, leg: bool, motion: bool, pre: Option<&'static str>, pause: bool, mats: &[&'static str]) -> Result<PostSet> {
        let cf = self.color_format;
        let (comp_fs, comp_lin_fs) =
            if motion && !leg { ("fs_comp_motion", "fs_comp_lin_motion") } else { ("fs_comp", "fs_comp_lin") };
        let mut p = |fs: &'static str, f: vk::Format| self.post_pipe_v(fs, f, leg);
        let god = p("fs_god", HDR_FORMAT)?;
        let (grade, down, blur) = (p("fs_grade", HDR_FORMAT)?, p("fs_down", HDR_FORMAT)?, p("fs_blur", HDR_FORMAT)?);
        let (comp, copy) = (p(comp_fs, cf)?, p("fs_copy", cf)?);
        let pre = match pre {
            Some(m) => Some(p(m, HDR_FORMAT)?),
            None => None,
        };
        let pause = if pause { Some((p("fs_pause_down", HDR_FORMAT)?, p("fs_pause_blur", HDR_FORMAT)?)) } else { None };
        let mut out = Vec::with_capacity(mats.len() + 1);
        if !mats.is_empty() {
            out.push(p(comp_lin_fs, HDR_FORMAT)?);
            for (j, fs) in mats.iter().enumerate() {
                out.push(p(fs, if j + 1 == mats.len() { cf } else { HDR_FORMAT })?);
            }
        }
        Ok(PostSet { god, grade, down, blur, comp, copy, pre, pause, mats: out })
    }

    /// `leg`: the pipeline of the previous post.wgsl, for the A/B feature `post` (only built when the A/B tool is on).
    fn post_pipe_v(&mut self, fs: &'static str, out: vk::Format, leg: bool) -> Result<vk::Pipeline> {
        let k = (fs, out.as_raw(), leg);
        if let Some(&p) = self.post_pipes.get(&k) {
            return Ok(p);
        }
        let t0 = std::time::Instant::now();
        unsafe {
            let name = std::ffi::CString::new(fs).unwrap();
            let (vs_module, fs_module) = (self.post_stage("vs", leg)?, self.post_stage(fs, leg)?);
            let stages = [
                vk::PipelineShaderStageCreateInfo::default()
                    .stage(vk::ShaderStageFlags::VERTEX)
                    .module(vs_module)
                    .name(c"vs"),
                vk::PipelineShaderStageCreateInfo::default()
                    .stage(vk::ShaderStageFlags::FRAGMENT)
                    .module(fs_module)
                    .name(&name),
            ];
            let vi = vk::PipelineVertexInputStateCreateInfo::default();
            let ia = vk::PipelineInputAssemblyStateCreateInfo::default()
                .topology(vk::PrimitiveTopology::TRIANGLE_LIST);
            let vp = vk::PipelineViewportStateCreateInfo::default()
                .viewport_count(1)
                .scissor_count(1);
            let rs = vk::PipelineRasterizationStateCreateInfo::default()
                .polygon_mode(vk::PolygonMode::FILL)
                .cull_mode(vk::CullModeFlags::NONE)
                .line_width(1.0);
            let ms = vk::PipelineMultisampleStateCreateInfo::default()
                .rasterization_samples(vk::SampleCountFlags::TYPE_1);
            let ds = vk::PipelineDepthStencilStateCreateInfo::default();
            let att = [vk::PipelineColorBlendAttachmentState::default()
                .color_write_mask(vk::ColorComponentFlags::RGBA)];
            let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
            let dyns = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
            let dy = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyns);
            let formats = [out];
            let mut rendering =
                vk::PipelineRenderingCreateInfo::default().color_attachment_formats(&formats);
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
                .layout(self.post_pipe_layout)
                .push_next(&mut rendering);
            let _use = self.store.cache_use.read().unwrap_or_else(|p| p.into_inner());
            let p = self
                .device
                .create_graphics_pipelines(self.store.cache, &[info], None)
                .map_err(|(_, e)| anyhow!("post pipeline {fs}: {e}"))?[0];
            self.post_pipes.insert(k, p);
            crate::compile_log::record("post_pipe", &format!("{fs}/{}", out.as_raw()), t0.elapsed().as_micros() as u64, true);
            Ok(p)
        }
    }

    fn rt(&mut self, format: vk::Format, w: u32, h: u32, depth: bool, name: &str) -> Result<Rt> {
        let (usage, aspect) = if depth {
            (
                vk::ImageUsageFlags::DEPTH_STENCIL_ATTACHMENT | vk::ImageUsageFlags::SAMPLED,
                vk::ImageAspectFlags::DEPTH,
            )
        } else {
            (
                vk::ImageUsageFlags::COLOR_ATTACHMENT
                    | vk::ImageUsageFlags::SAMPLED
                    | vk::ImageUsageFlags::TRANSFER_SRC
                    | vk::ImageUsageFlags::TRANSFER_DST,
                vk::ImageAspectFlags::COLOR,
            )
        };
        let (image, view, alloc) = self.image(format, w, h, 1, vk::SampleCountFlags::TYPE_1, usage, aspect, name)?;
        Ok(Rt {
            image,
            view,
            alloc,
            width: w,
            height: h,
        })
    }

    fn ensure_targets(&mut self, w: u32, h: u32) -> Result<()> {
        if self.hdr.as_ref().is_some_and(|r| r.width == w && r.height == h) {
            return Ok(());
        }
        for r in [self.hdr.take(), self.depth.take(), self.graded.take(), self.destc.take(), self.distortion.take()].into_iter().flatten() {
            self.defer(Garbage::Image(r.image, r.view, r.alloc));
        }
        if let Some(b) = self.bloom.take() {
            for r in b {
                self.defer(Garbage::Image(r.image, r.view, r.alloc));
            }
        }
        if let Some(r) = self.pause_rt.take() {
            self.defer(Garbage::Image(r.image, r.view, r.alloc));
        }
        self.pause.reset();
        self.hdr = Some(self.rt(HDR_FORMAT, w, h, false, "n1 hdr")?);
        self.depth = Some(self.rt(DEPTH_FORMAT, w, h, true, "n1 depth")?);
        let (bw, bh) = ((w / 4).max(1), (h / 4).max(1));
        let a = self.rt(HDR_FORMAT, bw, bh, false, "n1 post q0")?;
        let b = self.rt(HDR_FORMAT, bw, bh, false, "n1 post q1")?;
        let c = self.rt(HDR_FORMAT, bw, bh, false, "n1 post q2")?;
        self.bloom = Some([a, b, c]);
        self.pause_rt = Some(self.rt(HDR_FORMAT, bw, bh, false, "n1 pause blur")?);
        if self.god.is_none() {
            self.god = Some(self.rt(HDR_FORMAT, GOD_GRID, GOD_GRID, false, "n1 god rays")?);
            self.god_mask = Some(self.rt(vk::Format::R8_UNORM, GOD_GRID, GOD_GRID, false, "n1 god mask")?);
            self.god_depth = Some(self.rt(DEPTH_FORMAT, GOD_GRID, GOD_GRID, true, "n1 god mask depth")?);
        }
        self.graded = Some(self.rt(HDR_FORMAT, w, h, false, "n1 graded")?);
        self.destc = Some(self.rt(HDR_FORMAT, w, h, false, "n1 dest color")?);
        if let Some(m) = self.outline_mask.take() {
            self.defer(Garbage::Image(m.image, m.view, m.alloc));
        }
        if self.knobs.outline != 0 {
            self.outline_mask = Some(self.rt(outline::MASK_FORMAT, w, h, false, "n1 outline mask")?);
        }
        Ok(())
    }

    /// A per-frame slot whose last use has completed, with at least `need` bytes.
    fn slot(&mut self, need: u64, serial: u64, completed: u64) -> Result<usize> {
        let i = match self.slots.iter().position(|s| s.serial <= completed) {
            Some(i) => i,
            None => {
                let buf = self.buffer(
                    need.next_power_of_two(),
                    vk::BufferUsageFlags::UNIFORM_BUFFER | vk::BufferUsageFlags::STORAGE_BUFFER,
                    "n1 frame",
                )?;
                let set = self.alloc_set(self.set0_layout)?;
                let mut post_sets = [vk::DescriptorSet::null(); POST_PASSES];
                for s in &mut post_sets {
                    *s = self.alloc_set(self.post_layout)?;
                }
                let pset = self.alloc_set(self.pg.g_layout)?;
                self.slots.push(Slot {
                    buf,
                    set,
                    post_sets,
                    distortion_set: vk::DescriptorSet::null(),
                    ao_sets: [vk::DescriptorSet::null(); 2],
                    pbuf: Buf::null(),
                    pset,
                    serial: 0,
                });
                self.slots.len() - 1
            }
        };
        if self.slots[i].buf.cap < need {
            let buf = self.buffer(
                need.next_power_of_two(),
                vk::BufferUsageFlags::UNIFORM_BUFFER | vk::BufferUsageFlags::STORAGE_BUFFER,
                "n1 frame",
            )?;
            let old = std::mem::replace(&mut self.slots[i].buf, buf);
            self.free(Garbage::Buffer(old)); // its last use has completed
        }
        self.slots[i].serial = serial;
        Ok(i)
    }

    /// Brings the GPU copy of the vertex-light words (`light_cpu`) up to date. `cmd` is outside any render pass.
    ///
    /// B-264: when the words outgrow the buffer, the old way allocated a bigger one and rewrote *every* word from the CPU
    /// (plus a second temporary copy of them) in the first scene frame: 36-59 ms on a laptop once three levels' lights
    /// (27 MB) crossed 16 MB. Now the old words are copied by the GPU (`cmd_copy_buffer`, ~2 ms of GPU time) and the CPU
    /// writes only the words appended since the last sync; `upload` syncs too, so those arrive on loading frames, a few
    /// per frame, instead of all in the first scene frame. `BOTS_N1_LIGHT_GROW=0`: the old path.
    fn sync_light(&mut self, cmd: vk::CommandBuffer) -> Result<()> {
        let fast = self.knobs.light_grow;
        let plan = light_sync_plan(self.light_cpu.len(), self.light_dirty_from, self.light.cap, fast);
        if let Some(cap) = plan.grow_to {
            let usage = vk::BufferUsageFlags::STORAGE_BUFFER
                | vk::BufferUsageFlags::TRANSFER_SRC
                | vk::BufferUsageFlags::TRANSFER_DST;
            if plan.gpu_copy_words > 0 {
                // The words below the copy limit must be current in the old buffer when the GPU copies them: apply the
                // patches (reused decal ranges) to it first. Patches above the limit come with the CPU tail below.
                let limit = plan.gpu_copy_words;
                for &(from, to) in &self.light_patches {
                    let to = to.min(limit);
                    if from < to {
                        let src: &[u8] = bytemuck::cast_slice(&self.light_cpu[from..to]);
                        self.light.bytes()[from * 4..from * 4 + src.len()].copy_from_slice(src);
                    }
                }
            }
            let buf = self.buffer(cap, usage, "n1 light")?;
            let old = std::mem::replace(&mut self.light, buf);
            if plan.gpu_copy_words > 0 {
                let bytes = plan.gpu_copy_words as u64 * 4;
                unsafe {
                    self.device.cmd_copy_buffer(
                        cmd,
                        old.buffer,
                        self.light.buffer,
                        &[vk::BufferCopy { src_offset: 0, dst_offset: 0, size: bytes }],
                    );
                    let b = [vk::BufferMemoryBarrier::default()
                        .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                        .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::TRANSFER_READ)
                        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                        .buffer(self.light.buffer)
                        .offset(0)
                        .size(bytes)];
                    self.device.cmd_pipeline_barrier(
                        cmd,
                        vk::PipelineStageFlags::TRANSFER,
                        vk::PipelineStageFlags::VERTEX_SHADER
                            | vk::PipelineStageFlags::FRAGMENT_SHADER
                            | vk::PipelineStageFlags::TRANSFER, // a second growth copies from this buffer
                        vk::DependencyFlags::empty(),
                        &[],
                        &b,
                        &[],
                    );
                }
                self.light_patches.clear(); // below the limit: in the old buffer, now copied; above: in the tail
                self.light_copy_serial = self.last_serial;
            }
            // The old buffer is freed once the submission this copy is part of has completed (`last_serial` is current).
            self.defer(Garbage::Buffer(old));
            self.light_dirty_from = plan.cpu_from;
            self.laps.lap("sync_light_grow");
            if record_log_ms().is_some() {
                eprintln!(
                    "n1ffi: record-log light buffer grown to {} MB for {} MB of words ({} MB by GPU copy)",
                    cap >> 20,
                    (self.light_cpu.len() * 4) >> 20,
                    (plan.gpu_copy_words * 4) >> 20
                );
            }
        }
        if self.light_dirty_from < self.light_cpu.len() {
            // Appends only: the GPU may still read the earlier words, which don't change.
            let from = self.light_dirty_from;
            let src: &[u8] = bytemuck::cast_slice(&self.light_cpu[from..]);
            if fast {
                self.light.bytes()[from * 4..from * 4 + src.len()].copy_from_slice(src);
            } else {
                let tmp = src.to_vec();
                self.light.bytes()[from * 4..from * 4 + tmp.len()].copy_from_slice(&tmp);
            }
            self.light_dirty_from = self.light_cpu.len();
            self.laps.lap("sync_light_copy");
        }
        // A patch written by the CPU while the growth copy has not run yet would be overwritten by the copy's older words;
        // it waits (a reused decal range shows its previous words for a frame or two, once per growth).
        if self.light_copy_serial > self.completed {
            return Ok(());
        }
        for (from, to) in std::mem::take(&mut self.light_patches) {
            let src: Vec<u8> = bytemuck::cast_slice(&self.light_cpu[from..to]).to_vec();
            self.light.bytes()[from * 4..from * 4 + src.len()].copy_from_slice(&src);
        }
        Ok(())
    }

    fn flush_uploads(&mut self, cmd: vk::CommandBuffer, serial: u64) -> u32 {
        let n = self.pending.len() as u32;
        if n == 0 {
            return 0;
        }
        let pending = std::mem::take(&mut self.pending);
        unsafe {
            let range = |mips| vk::ImageSubresourceRange {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                base_mip_level: 0,
                level_count: mips,
                base_array_layer: 0,
                layer_count: 1,
            };
            let to_dst: Vec<vk::ImageMemoryBarrier> = pending
                .iter()
                .map(|u| {
                    vk::ImageMemoryBarrier::default()
                        .src_access_mask(vk::AccessFlags::empty())
                        .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                        .old_layout(vk::ImageLayout::UNDEFINED)
                        .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                        .image(u.image)
                        .subresource_range(range(u.mips))
                })
                .collect();
            self.device.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &to_dst,
            );
            for u in &pending {
                self.device.cmd_copy_buffer_to_image(
                    cmd,
                    u.staging.buffer,
                    u.image,
                    vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                    &u.regions,
                );
            }
            let to_read: Vec<vk::ImageMemoryBarrier> = pending
                .iter()
                .map(|u| {
                    vk::ImageMemoryBarrier::default()
                        .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                        .dst_access_mask(vk::AccessFlags::SHADER_READ)
                        .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                        .new_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
                        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                        .image(u.image)
                        .subresource_range(range(u.mips))
                })
                .collect();
            self.device.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::FRAGMENT_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &to_read,
            );
        }
        for u in pending {
            self.defer_at(serial, Garbage::Buffer(u.staging));
        }
        n
    }

    /// BC5 textures can be sampled (normal maps stay two-channel).
    pub fn bc5_ok(&self) -> bool {
        self.bc_ok[3]
    }

    /// Instances in the last frame lit by a light environment.
    pub fn env_bound(&self) -> u32 {
        self.inst_env.iter().filter(|&&e| e != NONE).count() as u32
    }

    /// Picks up shaders the workers finished since the last frame.
    fn resolve_shaders(&mut self) {
        if self.unresolved.is_empty() {
            return;
        }
        let store = self.store.clone();
        let mats = &mut self.materials;
        self.unresolved.retain(|&i| {
            let m = &mut mats[i as usize];
            match store.module_lookup(m.skey) {
                Some(id) => {
                    m.shader = id;
                    false
                }
                None => true,
            }
        });
    }

    fn scene_key(k: &Key, dyn_cull: bool) -> SceneKey {
        SceneKey {
            shader: k.shader,
            blend: k.blend,
            depth_read_only: crate::store::scene_depth_read_only(k.soft, k.blend),
            skin: k.skin,
            distortion: false,
            god_mask: None,
            velocity: false,
            cull: if dyn_cull { 0 } else { k.two_sided as u8 | (k.mirrored as u8) << 1 },
            masks: k.masks,
        }
    }

    fn distortion_key(k: &Key, dyn_cull: bool) -> SceneKey {
        SceneKey { distortion: true, depth_read_only: true, masks: false, ..Self::scene_key(k, dyn_cull) }
    }

    /// Is the pipeline for this draw built? If not, asks for it (once) and says no.
    fn pipe_ready(&mut self, k: &Key) -> bool {
        if k.shader == NO_SHADER {
            return false;
        }
        // Same-frame A/B `litpipe` draws every static draw with `fs` in its A arm: have those pipelines built too.
        if !k.skin && !k.masks && crate::ab::config().is_some_and(|c| c.flags_a & crate::ab::LIT_PIPE != 0) {
            let a = Self::scene_key(&Key { masks: true, ..*k }, self.dyn_cull);
            if !self.ready.contains_key(&a) {
                if let Some(p) = self.store.pipe_lookup(crate::store::AnyKeyRef::Scene(a)) {
                    self.ready.insert(a, p);
                } else if self.miss_logged.insert(a) {
                    self.store.want_scene_pipe(a);
                }
            }
        }
        let sk = Self::scene_key(k, self.dyn_cull);
        if self.ready.contains_key(&sk) {
            return true;
        }
        if let Some(p) = self.store.pipe_lookup(crate::store::AnyKeyRef::Scene(sk)) {
            self.ready.insert(sk, p);
            return true;
        }
        if self.miss_logged.insert(sk) {
            self.store.want_scene_pipe(sk);
        }
        false
    }

    /// Never block on a compile: a draw whose shader or pipeline isn't ready is drawn with the grey stand-in (opaque
    /// ones) or left out (blended ones), and the missing pipeline is built by a worker.
    fn fix_draws(&mut self, grey: u32) {
        let grey_shader = self.materials.get(grey as usize).map(|m| m.shader).unwrap_or(NO_SHADER);
        let mut draws = std::mem::take(&mut self.draws);
        let mut skipped = 0u32;
        let mut fallback = 0u64;
        draws.retain_mut(|d| {
            if self.pipe_ready(&d.key) {
                return true;
            }
            // A draw whose cached static lights reach it while its `fs` pipeline is still being built: drawn without
            // those lights (the `fs_nomask` pipeline) for those frames rather than not at all.
            if d.key.masks {
                let k = Key { masks: false, ..d.key };
                if self.pipe_ready(&k) {
                    d.key = k;
                    fallback += 1;
                    return true;
                }
            }
            if !blended(d.key.blend) && grey_shader != NO_SHADER {
                let k = Key { shader: grey_shader, blend: 0, soft: false, ..d.key };
                if self.pipe_ready(&k) {
                    d.key = k;
                    d.mat = grey;
                    fallback += 1;
                    return true;
                }
            }
            skipped += 1;
            false
        });
        self.draws = draws;
        self.ctr.fallback_draws += fallback;
        self.ctr.draws_no_pipe += skipped as u64;
        self.ctr.partial_frames += (skipped > 0) as u32;
    }

    /// Builds this frame's instances and sorted draw list. `env_map`: N1 env handle -> light environment index.
    fn build(
        &mut self,
        view_proj: &[f32; 16],
        eye: [f32; 3],
        instances: &[Instance],
        overrides: &[u32],
        skin: &SkinFrame,
        env_map: &[u32],
        god_on: bool,
        motion_on: bool,
        st: &mut FrameStats,
    ) {
        let planes = scenekit::frustum_planes(view_proj);
        let grey = self.grey_material();
        self.laps.lap("build_grey");
        self.resolve_shaders();
        self.laps.lap("build_resolve_shaders");
        self.gpu_insts.clear();
        self.motion_objects.clear();
        self.spheres.clear();
        self.inst_env.clear();
        self.inst_receiver.clear();
        self.inst_outline.clear();
        self.draws.clear();
        self.god_draws.clear();
        st.instances = instances.len() as u32;
        let env_of = |h: u32| -> u32 {
            if h == NONE {
                NONE
            } else {
                env_map.get(h as usize).copied().unwrap_or(NONE)
            }
        };
        for inst in instances {
            let Some(mesh) = self.mesh_info.get(inst.mesh as usize) else {
                st.missing_mesh += 1;
                continue;
            };
            let m = &inst.transform;
            let c = mesh.center;
            let wc = [
                c[0] * m[0] + c[1] * m[4] + c[2] * m[8] + m[12],
                c[0] * m[1] + c[1] * m[5] + c[2] * m[9] + m[13],
                c[0] * m[2] + c[1] * m[6] + c[2] * m[10] + m[14],
            ];
            let row = |r: usize| {
                (m[r * 4] * m[r * 4] + m[r * 4 + 1] * m[r * 4 + 1] + m[r * 4 + 2] * m[r * 4 + 2])
                    .sqrt()
            };
            let radius = mesh.radius * row(0).max(row(1)).max(row(2));
            if planes
                .iter()
                .any(|p| p[0] * wc[0] + p[1] * wc[1] + p[2] * wc[2] + p[3] < -radius)
            {
                st.culled += 1;
                continue;
            }
            let det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8])
                + m[2] * (m[4] * m[9] - m[5] * m[8]);
            let mut g = GpuInstance {
                model: swz_model(m),
                light_base: 0,
                flags: 0,
                p1: 0,
                p2: 0,
                sc: [[0.0; 4]; 3],
                lm_xf: [1.0, 1.0, 0.0, 0.0],
                cached_shadow: [0; 4],
            };
            let mut lm = self.default_lm;
            match self.lights.get(inst.light as usize) {
                Some(LightInfo::Words { base, count, sc }) if *count == mesh.vertex_count => {
                    g.flags = 1;
                    g.light_base = *base as i32;
                    g.sc = *sc;
                }
                Some(LightInfo::Map { set, sc, xf }) => {
                    g.flags = 2;
                    g.sc = *sc;
                    g.lm_xf = *xf;
                    lm = *set;
                }
                Some(LightInfo::Unbaked) => {
                    // Unbaked C1InterpActors match the sun's Dynamic channel, and their bounds fall inside its
                    // exclusion brush, so direct sunlight is skipped in retail.
                    let sun = inst.light_channels & self.lighting.sun_channels != 0 && inst.sun_excluded == 0;
                    g.sc[0][3] = if sun { 1.0 } else { 2.0 };
                    if inst.scene_info != 0 {
                        g.sc[0][..3].copy_from_slice(&inst.sky[0]);
                        g.sc[1][..3].copy_from_slice(&inst.sky[1]);
                        g.sc[1][3] = 1.0;
                    }
                }
                _ => {}
            }
            if let Some(cached) = self.cached_shadows.get(&inst.light) {
                let mut ids = [0xffff_ffffu32; 2];
                for (i, (guid, vertices)) in cached.maps.iter().enumerate() {
                    if vertices.is_some_and(|n| n != mesh.vertex_count as usize) {
                        continue;
                    }
                    if let Some(&id) = self.lighting.level_light_ids.get(guid)
                        && !self.lighting.is_fill(id as usize)
                    {
                        let shift = (i % 4) * 8;
                        ids[i / 4] = (ids[i / 4] & !(0xff << shift)) | (id << shift);
                    }
                }
                if ids != [0xffff_ffff; 2] {
                    let r = mesh.reach_radius * row(0).max(row(1)).max(row(2));
                    let reach = self.cached_reach(ids, [wc[0], wc[2], wc[1]], r);
                    g.cached_shadow = [cached.base * 3, cached.maps.len() as u32 | (reach << 8), ids[0], ids[1]];
                    lm = cached.set.unwrap_or(lm);
                }
            }
            // `fs` only where a cached light can reach (any masked slot at all under the same-frame A/B, whose `litall` A
            // arm evaluates every slot); `fs_nomask` for the rest.
            let masks = if crate::ab::enabled() { g.cached_shadow[1] & 0xff != 0 } else { g.cached_shadow[1] >> 8 != 0 };
            let has_unmasked = self.lighting.unmasked_ids(inst.scene_info, g.sc[1][3] == 1.0).next().is_some();
            let ii = self.gpu_insts.len() as u32;
            self.gpu_insts.push(g);
            if motion_on {
                self.motion_objects.push((inst.scene_info != 0).then_some((
                    motion::Key { attachment: inst.scene_info, mesh: inst.mesh, skin: false },
                    motion::Pose { transform: inst.transform, scale: inst.motion_blur_scale,
                        bounds: ([wc[0], wc[2], wc[1]], radius), ..Default::default() },
                )));
            }
            self.spheres.push(([wc[0], wc[2], wc[1]], radius));
            self.inst_env.push(env_of(inst.env));
            self.inst_receiver.push(inst.scene_info);
            self.inst_outline.push(false);
            let mut translucent_instance = None;
            let dist =
                ((wc[0] - eye[0]).powi(2) + (wc[1] - eye[1]).powi(2) + (wc[2] - eye[2]).powi(2))
                    .sqrt();
            let occluder = god_on && inst.occluder != 0;
            for (si, s) in mesh.sections.iter().enumerate() {
                let mut mat = s.material;
                if (si as u32) < inst.mat_count
                    && let Some(&o) = overrides.get((inst.mat_offset + si as u32) as usize)
                    && o != NONE
                {
                    if o == scenekit::SKIP {
                        continue;
                    }
                    mat = o;
                }
                if mat as usize >= self.materials.len() {
                    mat = grey;
                }
                let Some(mt) = self.materials.get(mat as usize) else {
                    continue;
                };
                let blend = blend_of(mt.blend);
                // The guest register hook only sees opaque and masked passes. Translucent
                // sections sharing this instance keep their ordinary light list.
                let draw_instance = if has_unmasked && blend > 1 {
                    *translucent_instance.get_or_insert_with(|| {
                        let id = self.gpu_insts.len() as u32;
                        self.gpu_insts.push(g);
                        if motion_on { self.motion_objects.push(None); }
                        self.spheres.push(self.spheres[ii as usize]);
                        self.inst_env.push(self.inst_env[ii as usize]);
                        self.inst_receiver.push(0);
                        self.inst_outline.push(false);
                        id
                    })
                } else {
                    ii
                };
                let draw = Draw {
                    key: Key {
                        shader: mt.shader,
                        blend,
                        two_sided: mt.two_sided,
                        mirrored: det < 0.0,
                        skin: false,
                        soft: mt.soft,
                        masks,
                    },
                    mat,
                    lm,
                    mesh: inst.mesh,
                    first_index: s.first_index,
                    index_count: s.index_count,
                    instance: draw_instance,
                    depth: dist,
                    casts_shadow: blend == 0 && inst.casts_dynamic_shadow != 0,
                };
                if occluder && blend < 2 {
                    self.god_draws.push((draw, mt.casts_god_rays));
                }
                self.draws.push(draw);
            }
        }
        let skin_base = self.gpu_insts.len() as u32;
        for si in &skin.insts {
            let mut model = [0f32; 16];
            model[0] = 1.0;
            model[5] = 1.0;
            model[10] = 1.0;
            model[15] = 1.0;
            let mut sc = [[0.0; 4]; 3];
            if let Some(sky) = si.sky {
                sc[0][..3].copy_from_slice(&sky[0]);
                sc[1][..3].copy_from_slice(&sky[1]);
                sc[0][3] = if self.lighting.receives_sun(si.scene_info) { 1.0 } else { 2.0 };
                sc[1][3] = 1.0;
            }
            self.gpu_insts.push(GpuInstance {
                model,
                light_base: 0,
                flags: 0,
                p1: si.bone_base,
                p2: 0,
                sc,
                lm_xf: [1.0, 1.0, 0.0, 0.0],
                cached_shadow: [0; 4],
            });
            let b = si.bounds;
            if motion_on {
                self.motion_objects.push((si.scene_info != 0).then_some((
                    motion::Key { attachment: si.scene_info, mesh: si.mesh, skin: true },
                    motion::Pose { transform: si.transform, scale: si.motion_blur_scale,
                        bounds: ([b[0], b[2], b[1]], b[3]), bones: [si.bone_base, si.bone_count], lod: si.lod },
                )));
            }
            self.spheres.push(([b[0], b[2], b[1]], b[3]));
            // B-345: in a stylized counter-kill n1 draws, the fighters' environments are empty; they take the kill's lights.
            self.inst_env.push(if self.lighting.merk { NONE } else { si.env });
            self.inst_receiver.push(if si.sky.is_some() { si.scene_info } else { 0 });
            self.inst_outline.push(si.outline);
        }
        for d in &skin.draws {
            let Some(mt) = self.materials.get(d.material as usize) else {
                continue;
            };
            let inst = &skin.insts[d.instance as usize];
            let b = inst.bounds;
            let blend = blend_of(mt.blend);
            let dist = ((b[0] - eye[0]).powi(2) + (b[1] - eye[1]).powi(2) + (b[2] - eye[2]).powi(2))
                .sqrt();
            let draw = Draw {
                key: Key {
                    shader: mt.shader,
                    blend,
                    two_sided: mt.two_sided,
                    mirrored: false,
                    skin: true,
                    soft: mt.soft,
                    masks: false,
                },
                mat: d.material,
                lm: self.default_lm,
                mesh: d.mesh,
                first_index: d.first_index,
                index_count: d.index_count,
                instance: skin_base + d.instance,
                depth: dist,
                casts_shadow: blend == 0 && inst.casts_dynamic_shadow,
            };
            if god_on && skin.insts[d.instance as usize].occluder && draw.key.blend < 2 {
                self.god_draws.push((draw, mt.casts_god_rays));
            }
            self.draws.push(draw);
        }
        // Clear the mask to zero and draw opaque occluders depth-only, then the cutouts and sky writers.
        self.god_draws.sort_unstable_by_key(|(dr, sky)| {
            let k = dr.key;
            (*sky, k.blend, k.skin, k.two_sided, k.mirrored, if k.blend == 1 { k.shader } else { 0 }, dr.mesh)
        });
        self.batch_god_draws();
        self.laps.lap("build_insts");
        self.fix_draws(grey);
        self.prefer_lightmapped_draws();
        self.laps.lap("build_fix_draws");
        // Opaque/masked by state; blended back to front. B-231 experiment (`BOTS_N1_SORT`): 1 = front to back inside
        // each pipeline, 2 = opaque/masked front to back (fewer shaded fragments behind early depth, more binds).
        let sort = self.knobs.opaque_sort;
        self.draws.sort_by(|a, b| {
            let (ab, bb) = (blended(a.key.blend), blended(b.key.blend));
            let near = |a: &Draw, b: &Draw| a.depth.partial_cmp(&b.depth).unwrap_or(std::cmp::Ordering::Equal);
            ab.cmp(&bb).then_with(|| {
                if ab {
                    b.depth
                        .partial_cmp(&a.depth)
                        .unwrap_or(std::cmp::Ordering::Equal)
                } else if sort == 1 {
                    a.key.cmp(&b.key).then_with(|| near(a, b))
                } else if sort == 2 {
                    near(a, b).then_with(|| (a.key, a.mat, a.lm, a.mesh).cmp(&(b.key, b.mat, b.lm, b.mesh)))
                } else {
                    (a.key, a.mat, a.lm, a.mesh).cmp(&(b.key, b.mat, b.lm, b.mesh))
                }
            })
        });
        self.debug_filter_draws();
        self.log_draws();
    }

    /// Some gameplay sublevels carry the same opaque section as the art sublevel, without its lightmap.
    /// At an exact depth tie retail draws the lightmapped copy over it. Keep that copy when both draws are ready.
    fn prefer_lightmapped_draws(&mut self) {
        let opaque = |d: &Draw| d.key.blend == 0 && !d.key.skin;
        let instances = &self.gpu_insts;
        let unbaked = |d: &Draw| opaque(d) && instances[d.instance as usize].sc[1][3] == 1.0;
        let placement = |d: &Draw| (
            d.mesh, d.mat, d.first_index, d.index_count, instances[d.instance as usize].model.map(f32::to_bits),
        );
        let mut copies: HashMap<_, _> = self.draws.iter().filter(|d| unbaked(d))
            .map(|d| (placement(d), false)).collect();
        if copies.is_empty() { return; }
        let mut overlap = false;
        for d in self.draws.iter().filter(|d| opaque(d) && instances[d.instance as usize].flags == 2) {
            if let Some(lightmapped) = copies.get_mut(&placement(d)) {
                *lightmapped = true;
                overlap = true;
            }
        }
        if overlap {
            self.draws.retain(|d| !unbaked(d) || copies.get(&placement(d)) != Some(&true));
        }
    }

    /// Debug switches for finding what draws a haze (B-327), for A/B in one running session. Debug bits 22-24
    /// (`hybrid n1debug`) leave out every translucent / additive / modulate draw. `BOTS_N1_SKIP_FILE=<path>` names a
    /// text file read every 15 frames with `key=value` lines: `mats=a,b` (material ids, the numbers in the
    /// `BOTS_N1_COMPILE_LOG=1` lines), `blend=<mask>` (bit per blend code: 0 opaque, 1 masked, 2 translucent, 3 additive,
    /// 4 modulate), `idx=lo-hi` (positions in the frame's draw order, 0-based, from the first drawlog line) and
    /// `dump=1` (one drawlog dump on the next frame). A left-out draw keeps its place with no indices.
    fn debug_filter_draws(&mut self) {
        let bits = self.debug_bits;
        let blend_bits = (bits >> 22) & 7;
        let file = self.skip_file();
        // Debug bit 25 (`hybrid n1debug`): hard edges; bit 26: PixelDepth as the distance to the eye.
        self.dbg_soft = self.soft_alpha && bits & (1 << 25) == 0 && file.as_ref().map_or(true, |f| f.5);
        self.dbg_planar = bits & (1 << 26) == 0 && file.as_ref().map_or(!planar_depth_off(), |f| f.6);
        if blend_bits == 0 && file.is_none() {
            return;
        }
        let (mats, fblend, lo, hi, dump) = file.map(|f| (f.0, f.1, f.2, f.3, f.4)).unwrap_or_default();
        for (i, d) in self.draws.iter_mut().enumerate() {
            let by_blend = d.key.blend >= 2 && (blend_bits >> (d.key.blend - 2)) & 1 != 0;
            let by_file = mats.contains(&d.mat) || (fblend >> d.key.blend) & 1 != 0 || (i as u32 >= lo && (i as u32) < hi);
            if by_blend || by_file {
                d.index_count = 0;
            }
        }
        if dump {
            self.dump_draws_once();
        }
    }

    fn skip_file(&self) -> Option<SkipCfg> {
        use std::sync::Mutex;
        static ST: Mutex<(u64, Option<SkipCfg>)> = Mutex::new((0, None));
        let path = std::env::var("BOTS_N1_SKIP_FILE").ok()?;
        let mut st = ST.lock().ok()?;
        st.0 += 1;
        if st.0 % 15 == 1 {
            let mut v: SkipCfg = (Vec::new(), 0u32, 0u32, 0u32, false, true, true);
            if let Ok(t) = std::fs::read_to_string(&path) {
                for l in t.lines() {
                    let Some((k, val)) = l.split_once('=') else { continue };
                    match k.trim() {
                        "mats" => v.0 = val.split(',').filter_map(|x| x.trim().parse().ok()).collect(),
                        "blend" => v.1 = val.trim().parse().unwrap_or(0),
                        "idx" => {
                            if let Some((a, b)) = val.split_once('-') {
                                v.2 = a.trim().parse().unwrap_or(0);
                                v.3 = b.trim().parse().unwrap_or(0);
                            }
                        }
                        "dump" => v.4 = val.trim() == "1",
                        // B-327, for a same-pose A/B in one session: `soft=0` draws soft-edged cards with a hard edge,
                        // `pixdepth=euclid` gives PixelDepth the distance to the eye instead of the planar depth.
                        "soft" => v.5 = val.trim() != "0",
                        "pixdepth" => v.6 = val.trim() != "euclid",
                        _ => {}
                    }
                }
            }
            st.1 = Some(v);
        } else if let Some(v) = st.1.as_mut() {
            v.4 = false;
        }
        st.1.clone()
    }

    fn dump_draws_once(&self) {
        for (i, d) in self.draws.iter().enumerate() {
            let sp = self.spheres.get(d.instance as usize).copied().unwrap_or(([0.0; 3], 0.0));
            eprintln!(
                "n1ffi: drawdump #{i} mat {} blend {} two_sided {} mesh {} idx {} depth {:.0} sphere ({:.0} {:.0} {:.0}) r {:.0}",
                d.mat, d.key.blend, d.key.two_sided, d.mesh, d.index_count, d.depth, sp.0[0], sp.0[1], sp.0[2], sp.1
            );
        }
        eprintln!("n1ffi: drawdump end");
    }

    /// `BOTS_N1_DRAWLOG=<N>`: every Nth frame, one line per draw in draw order (material id, blend, sides,
    /// mesh, shader built or not, bounds sphere in feed coordinates) plus the opaque count, for finding which
    /// material a see-through volume or haze is drawn with (B-297). Material ids map to paths with
    /// `BOTS_N1_COMPILE_LOG=1` ("material #N is PATH").
    fn log_draws(&self) {
        static EVERY: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
        static FRAME: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        let every = *EVERY.get_or_init(|| {
            std::env::var("BOTS_N1_DRAWLOG").ok().and_then(|v| v.parse().ok()).unwrap_or(0)
        });
        if every == 0 {
            return;
        }
        let f = FRAME.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        if f % every != 0 {
            return;
        }
        let near_r: f32 = std::env::var("BOTS_N1_DRAWLOG_NEAR").ok().and_then(|v| v.parse().ok()).unwrap_or(0.0);
        if near_r > 0.0 {
            for d in self.draws.iter().filter(|d| blended(d.key.blend) && d.depth < near_r) {
                let sp = self.spheres.get(d.instance as usize).copied().unwrap_or(([0.0; 3], 0.0));
                eprintln!(
                    "n1ffi: drawnear frame {f}: mat {} blend {} two_sided {} mesh {} idx {} depth {:.0} r {:.0}",
                    d.mat, d.key.blend, d.key.two_sided, d.mesh, d.index_count, d.depth, sp.1
                );
            }
        }
        let opaque = self.draws.iter().filter(|d| !blended(d.key.blend)).count();
        eprintln!("n1ffi: drawlog frame {f}: {} draws, {opaque} opaque/masked", self.draws.len());
        for (i, d) in self.draws.iter().enumerate() {
            let sp = self.spheres.get(d.instance as usize).copied().unwrap_or(([0.0; 3], 0.0));
            eprintln!(
                "n1ffi: drawlog   #{i} mat {} blend {} two_sided {} skin {} mesh {} idx {} shader {} depth {:.0} sphere ({:.0} {:.0} {:.0}) r {:.0} light {} env {}",
                d.mat,
                d.key.blend,
                d.key.two_sided,
                d.key.skin,
                d.mesh,
                d.index_count,
                if d.key.shader == NO_SHADER { "pending".to_string() } else { d.key.shader.to_string() },
                d.depth,
                sp.0[0],
                sp.0[1],
                sp.0[2],
                sp.1,
                // 0 none (ambient + sun), 1 vertex light, 2 lightmap (the shader's `flags`); the light environment index or -1.
                self.gpu_insts.get(d.instance as usize).map_or(9, |g| g.flags),
                self.inst_env.get(d.instance as usize).map_or(-1, |&e| if e == NONE { -1 } else { e as i64 })
            );
        }
    }

    /// Records the frame into `cmd`, which must be outside any render pass / dynamic rendering. `serial` is the
    /// host's number for the submission `cmd` goes into (monotonic); `completed` the newest one known finished.
    /// `instances` carry renderer ids (`Backend::add_*` results), as does `overrides`.
    #[allow(clippy::too_many_arguments)]
    pub fn record(
        &mut self,
        cmd: vk::CommandBuffer,
        target: &Target,
        view_proj: &[f32; 16],
        eye: [f32; 3],
        instances: &[Instance],
        overrides: &[u32],
        skin: &SkinFrame,
        env_map: &[u32],
        serial: u64,
        completed: u64,
    ) -> Result<FrameStats> {
        let t0 = std::time::Instant::now();
        self.laps.begin();
        // B-199: `upload` may already have recorded into the same submission, so an equal serial is fine.
        if serial < self.last_serial {
            bail!("serial {serial} before {}", self.last_serial);
        }
        self.retire(completed);
        self.ab_poll(completed);
        self.laps.lap("retire");
        // The serial must move before anything recorded into `cmd` is deferred: `defer` frees at `last_serial + 1`, and
        // with the old value the upload staging buffers were freed once the *previous* n1 submission's successor
        // completed. The host submits command buffers without n1 work in between (frames > scenes), so that could be
        // before `cmd` ran: the copy then read freed memory, a GPU page fault and a TDR on Intel/Windows.
        self.last_serial = serial;
        // Staging buffers are deferred to `serial` itself (B-199), so `upload` and this agree.
        let uploads = self.flush_uploads(cmd, serial);
        self.laps.lap("flush_uploads");
        let mut st = FrameStats {
            uploads,
            ..Default::default()
        };
        // Debug bit 17 (131072) turns the pass off for an A/B in one session (B-313).
        let god = if self.knobs.post && target.god_rays && self.debug_bits & 131072 == 0 {
            self.lighting.post.god_fields()
        } else {
            None
        };
        let motion_view = target.motion.filter(|_| self.knobs.post);
        self.build(view_proj, eye, instances, overrides, skin, env_map, god.is_some(), motion_view.is_some(), &mut st);
        let mut motion = self.motion.frame(motion_view, target.rect, &self.motion_objects,
            &skin.bones, serial);
        self.laps.lap("build_tail_sort");
        self.sync_light(cmd)?;
        self.laps.lap("sync_light");

        // Per-instance light lists and environments.
        // `spheres`, not `gpu_insts`: the god-ray mask's batched instance copies follow the skinned instances.
        let skin_base = self.spheres.len() - skin.insts.len();
        let dynl = self.knobs.features & 16 != 0;
        let inst_words: Vec<[u32; 2]> = if dynl {
            let env = &self.inst_env;
            let lighting = &self.lighting;
            lighting.dyn_frame.instance_words(
                &self.spheres,
                |i| (env[i] != NONE).then_some(env[i] as usize),
                |i, id| {
                    // The mask owns this light on this receiver. Keep it out of the ordinary list.
                    let [_, count, low, high] = self.gpu_insts[i].cached_shadow;
                    count != 0 && [low, high].into_iter().flat_map(u32::to_le_bytes).any(|slot| slot as usize == id)
                },
                &lighting.extra_lights,
                |i| lighting.unmasked_ids(self.inst_receiver[i], self.gpu_insts[i].sc[1][3] == 1.0)
                    .filter(move |&id| i < skin_base || lighting.is_fill(id)),
                if self.knobs.dyn_lights { self.knobs.listed } else { 0 },
            )
        } else {
            vec![[0xFFFF_FFFF, 0]; self.gpu_insts.len()]
        };
        self.laps.lap("inst_words");
        // B-244 debug: bit 1 logs, once per set, every skinned instance's bounds and listed lights and every packed
        // dynamic light (position, radius, colour), to compare with the port's light passes on the same frame.
        if self.debug_bits & 2 != 0 {
            if !self.dyn_logged {
                self.dyn_logged = true;
                let ls = &self.lighting.dyn_frame.lights;
                eprintln!("n1ffi: dynlog {} lights, {} instances ({} skinned)", ls.len(), self.spheres.len(), skin.insts.len());
                for (i, l) in ls.iter().enumerate() {
                    eprintln!(
                        "n1ffi: dynlog light {i} pos ({:.1}, {:.1}, {:.1}) radius {:.1} rgb ({:.4}, {:.4}, {:.4}) falloff {:.2} spot {}",
                        l[0], l[1], l[2], 1.0 / l[3], l[4], l[5], l[6], l[7], l[12]
                    );
                }
                for (k, si) in skin.insts.iter().enumerate() {
                    let ii = skin_base + k;
                    let (c, r) = self.spheres[ii];
                    eprintln!(
                        "n1ffi: dynlog skin {k} bounds ({:.1}, {:.1}, {:.1}) r {:.1} env {} words {:08x} {}",
                        c[0], c[1], c[2], r, si.env as i32, inst_words[ii][0], inst_words[ii][1]
                    );
                }
            }
        } else {
            self.dyn_logged = false;
        }
        // B-230 debug A/B: bit 0 swaps in the other light colour mode (same lights, same order).
        let (lights, extra) = if self.debug_bits & 1 != 0 && self.lighting.dyn_lights_alt.len() == self.lighting.dyn_frame.lights.len() {
            (&self.lighting.dyn_lights_alt, &self.lighting.extra_lights_alt)
        } else {
            (&self.lighting.dyn_frame.lights, &self.lighting.extra_lights)
        };
        let mut lw = bytemuck::cast_slice(lights.as_slice()).to_vec();
        lw.extend_from_slice(bytemuck::cast_slice(extra.as_slice()));
        // B-245 debug A/B: bit 8 (256) swaps in the light environments packed in the other colour mode.
        let envs = if self.debug_bits & 256 != 0 && self.lighting.envs_alt.len() == self.lighting.dyn_frame.envs.len() {
            &self.lighting.envs_alt
        } else {
            &self.lighting.dyn_frame.envs
        };
        let ew: Vec<u8> = bytemuck::cast_slice(&envs.concat()).to_vec();
        self.laps.lap("light_pack");
        let n_inst = self.gpu_insts.len().max(1) as u64;
        let inst_at = DYN_AT;
        let idyn_at = align(inst_at + n_inst * std::mem::size_of::<GpuInstance>() as u64);
        let lights_at = align(idyn_at + n_inst * 8);
        let envs_at = align(lights_at + (lw.len() as u64).max(64));
        let bones_at = align(envs_at + (ew.len() as u64).max(208));
        let previous_bones = motion.as_ref().map_or(0, |f| f.previous_bones.len());
        let end_bones = bones_at + (skin.bones.len() + previous_bones).max(1) as u64 * 64;
        let (rw, rh) = (target.rect.extent.width.max(1), target.rect.extent.height.max(1));
        // B-189: this frame's shadows, after the bones.
        // HQ Character Shadows toggled while playing: the 1024 atlas exists only while it is on.
        if self.knobs.shadows {
            let res = shadow::atlas_res(self.knobs.shadow_res, target.high_character_shadows);
            if let Some(old) = unsafe { self.shadows.resize(&self.device, self.allocator.as_mut().unwrap(), res) } {
                self.defer(old);
            }
        }
        self.select_shadows(&swz_vp(view_proj), rw, rh, target.high_character_shadows, skin_base);
        self.shadow_receivers(skin_base);
        self.laps.lap("shadows_select");
        let shadows_at = align(end_bones);
        let shadows_end = shadows_at + self.shadows.frame.len().max(1) as u64 * std::mem::size_of::<shadow::GpuShadow>() as u64;
        let ao_at = align(shadows_end);
        let ao_ready = target.ambient_occlusion_strength > 0.0 && self.ao_gate.usable() && self.store.ao().is_some();
        let end = if ao_ready { ao_at + std::mem::size_of::<ao::Parameters>() as u64 } else { shadows_end };
        let si = self.slot(end, serial, completed)?;
        self.laps.lap("slot");

        self.ensure_targets(rw, rh)?;
        if motion.as_ref().is_some_and(motion::Frame::objects) {
            if let Err(e) = self.ensure_velocity(rw, rh) {
                n1log!(log::WARN, "n1ffi: motion blur disabled: {e:#}");
                self.motion.disable();
                motion = None;
            }
        }
        if self.samples != vk::SampleCountFlags::TYPE_1 {
            self.ensure_msaa(rw, rh)?;
        }
        // B-054: with anti-aliasing or sharpening on, the post chain writes `aa_ldr` and `aa_record` filters it into the target.
        let aa_plan = self.aa_plan();
        if aa_plan != self.aa_logged {
            n1log!(log::INFO, "summary: n1: anti-aliasing plan {:?} at {rw}x{rh}", aa_plan);
            self.aa_logged = aa_plan;
        }
        self.aa_ensure(rw, rh, aa_plan)?;
        let aa_ldr = if aa_plan.active() { self.aa_ldr() } else { None };
        self.laps.lap("ensure_targets");
        let eye_y = lightfeed::swz(eye);
        let env = if self.debug_bits & 2048 != 0 { &self.lighting.env_alt } else { &self.lighting.env };
        let mut globals = env.globals(
            swz_vp(view_proj),
            eye_y,
            self.time(),
        );
        // B-205 debug A/B: bit 14 (16384) puts the light environment key's specular back to the unscaled Phong.
        if self.debug_bits & 16384 != 0 {
            globals.sun_col[3] = 1.0;
        }
        if crate::light::fog_volumes_on() {
            globals.set_fog_volumes(&self.lighting.fog_vols);
        }
        // A failure while setting AO up (target or descriptor allocation) turns AO off for the session; the scene still draws.
        let ao_on = ao_ready && {
            let prepared = self.prepare_ao(si, ao_at, rw, rh, target.ambient_occlusion_strength, &globals);
            self.ao_gate.resolve(prepared)
        };
        let aniso_index = ANISO_OPTIONS.iter().position(|&level| level == target.anisotropic_filtering).unwrap_or(2);
        let (anisotropic_filtering, material_sampler) = self.material_samplers[aniso_index];
        self.applied = crate::N1Applied {
            valid: 1,
            aa_mode: aa_plan.mode as u32,
            sharpen: aa_plan.sharpen,
            ao_active: ao_on as u32,
            // AO that was asked for and can't run: its setup failed this session, or its pipelines didn't build.
            ao_failed: (!self.ao_gate.usable() || (target.ambient_occlusion_strength > 0.0 && self.store.ao().is_none())) as u32,
            pause_blur: 0,
            render_w: rw,
            render_h: rh,
            anisotropic_filtering,
        };
        let post_on = self.knobs.post;
        let pp = &self.lighting.post;
        let grade_on = post_on && pp.grade.is_some();
        let blur_on = post_on && pp.blurs(target.bloom, target.depth_of_field);
        // SfUber redirects the resolve to B, but both steps still read A. The
        // vertical pass overwrites the horizontal one, so only run the final pass.
        let bloom_blur_on = blur_on && pp.bloom_kernel_mix(target.bloom) != 0.0;
        let (bw, bh) = ((rw / 4).max(1), (rh / 4).max(1));
        let qt = [1.0 / bw as f32, 1.0 / bh as f32];
        let ft = [1.0 / rw as f32, 1.0 / rh as f32];
        let filter_width = bw * 4;
        let ka = if blur_on { crate::light::kernel_taps(pp.uber.blur_kernel, filter_width) } else { Vec::new() };
        let kb = if bloom_blur_on { crate::light::kernel_taps(pp.uber.bloom_kernel, filter_width) } else { Vec::new() };
        let off = if aa_ldr.is_some() {
            [0.0, 0.0]
        } else {
            [target.rect.offset.x as f32, target.rect.offset.y as f32]
        };
        let blk = |texel, dir, taps: &[(f32, f32)], offset| {
            pp.block(&crate::light::PostBlock {
                texel,
                dir,
                taps,
                unorm: self.encode_srgb,
                near: self.near,
                offset,
                fade: self.fade,
                display_gamma: self.display_gamma,
                bloom: target.bloom,
                depth_of_field: target.depth_of_field,
            })
        };
        // B-266: post materials after the composite (which then writes linear into a full-res target).
        let mut mats = if post_on { self.post_mat_passes() } else { vec![] };
        // B-292: the port runs the damage effect on the scene before the bloom and the composite (draws 425, then 428
        // to 432 read its result), so the glow and the 15% blur see the marks. `debug_bits` 65536 (`hybrid n1debug`) puts it
        // back after the composite with the other materials (16384 is B-205's specular switch); 32768 drops the 5% pinch.
        let damage_pre = if self.debug_bits & 65536 == 0 {
            mats.iter().position(|m| m.0 == "fs_damage").map(|k| {
                let mut m = mats.remove(k);
                m.1[1] = if self.debug_bits & 32768 == 0 { 0.05 } else { 0.0 };
                m
            })
        } else {
            None
        };
        // #56: the pause backdrop with the blur on (params[1]) is blurred once, on the first paused frame, into `pause_rt`; the
        // frames after that only read it.
        let pause_idx = mats.iter().position(|m| m.0 == "fs_pause" && m.1[1] > 0.5);
        let pause_step = {
            let key = crate::pause::PauseKey { size: (rw, rh), at: (target.rect.offset.x, target.rect.offset.y) };
            let before = self.pause.counts();
            let step = self.pause.step(pause_idx.is_some(), key);
            if step == crate::pause::PauseStep::Fill && before.0 < 4 {
                n1log!(log::INFO, "summary: n1: pause backdrop blurred at {}x{} into {}x{} (fill {} of this run)", rw, rh, (rw / 4).max(1), (rh / 4).max(1), before.0 + 1);
            }
            step
        };
        let names: Vec<&'static str> = damage_pre.iter().chain(mats.iter()).map(|m| m.0).collect();
        if names != self.post_mats_last {
            eprintln!(
                "n1ffi: post mats {:?} (params {:?}, time {:.2})",
                names,
                mats.iter().map(|m| m.1).collect::<Vec<_>>(),
                self.time()
            );
            self.post_mats_last = names;
        }
        let time = self.time();
        let mut blocks = vec![
            blk(ft, [0.0, 0.0], &[], [0.0, 0.0]), // grade
            blk(ft, [0.0, 0.0], &[], [0.0, 0.0]), // down
            blk(qt, [1.0, 0.0], &ka, [0.0, 0.0]), // blur A h
            blk(qt, [0.0, 1.0], &ka, [0.0, 0.0]), // blur A v
            blk(qt, [0.0, 1.0], &kb, [0.0, 0.0]), // blur B v
            blk(ft, [0.0, 0.0], &[], off),        // composite
            blk(ft, [0.0, 0.0], &[], off),        // copy
            blk(ft, [0.0, 0.0], &[], [0.0, 0.0]), // linear composite
        ];
        blocks[5][4][3] = if self.hdr_output { 2.0 } else { 0.0 };
        blocks[6][4][3] = blocks[5][4][3];
        for (j, (fs, params, _, pwl)) in mats.iter().enumerate() {
            let last = j + 1 == mats.len();
            let mut o = blk(ft, [0.0, 0.0], &[], if last { off } else { [0.0, 0.0] });
            o[4][3] = if last && self.hdr_output { 2.0 } else { last as u32 as f32 };
            o[5] = *params;
            if *fs == "fs_scope" {
                // 16:10 (1280x800): the lens is mapped for a 16:9 picture; correct its vertical mapping so it stays
                // round (src/hud_fit.h has the same factor for the HUD). 16:9 and wider: 1 = unchanged.
                o[5][1] = scope_shape_factor(rw, rh);
            }
            // g1.w: real time (wraps hourly, keeping f32 precision), for animation that runs while paused
            let real = (self.post_real0.elapsed().as_secs_f64() % 3600.0) as f32;
            o[6] = [time, pwl[0] as u32 as f32, pwl[1] as u32 as f32, real];
            blocks.push(o);
        }
        if self.hdr_output {
            let hdr_at = 10 + POST_TAPS;
            for o in &mut blocks {
                o[hdr_at] = [self.hdr_settings.paper_white, self.hdr_settings.peak, self.hdr_settings.ui_white, self.hdr_settings.exposure.exp2()];
                o[hdr_at + 1] = [self.hdr_settings.contrast, self.hdr_settings.highlights, self.hdr_settings.shadows, self.hdr_settings.saturation];
                o[hdr_at + 2][0] = self.hdr_settings.middle_gray;
            }
        }
        if let Some((_, params, _, pwl)) = &damage_pre {
            let mut o = blk(ft, [0.0, 0.0], &[], [0.0, 0.0]);
            o[4][3] = 0.0;
            o[5] = *params;
            let real = (self.post_real0.elapsed().as_secs_f64() % 3600.0) as f32;
            o[6] = [time, pwl[0] as u32 as f32, pwl[1] as u32 as f32, real];
            blocks.push(o);
        }
        debug_assert!(blocks.len() < POST_PASSES, "post passes: {} blocks before the god-rays set", blocks.len());
        // B-307: the god-rays pass is the last set; the composites read its texture when it ran.
        let god_on = god.is_some();
        if let Some(ab) = self.ab.as_mut() {
            ab.god_now = god_on;
        }
        if std::env::var("BOTS_N1_POST_LOG").is_ok_and(|v| v != "0") {
            thread_local!(static LAST: std::cell::Cell<Option<([f32; 4], [f32; 4])>> = const { std::cell::Cell::new(None) });
            if LAST.with(|l| l.replace(god)) != god {
                eprintln!("n1ffi: god rays {god:?} (light x y, magnitude, decay | colour^2.2, exposure)");
            }
        }
        while blocks.len() < POST_PASSES - 1 {
            blocks.push(blk(ft, [0.0, 0.0], &[], [0.0, 0.0]));
        }
        {
            let mut o = blk(qt, [0.0, 0.0], &[], [0.0, 0.0]);
            if let Some((g0, g1)) = god {
                o[5] = g0;
                o[6] = g1;
                // B-313 diagnostics, debug bits 18-19 (`hybrid n1debug`): 1 shows the ray texture, 2 the sky mask.
                let dbg = ((self.debug_bits >> 18) & 3) as f32;
                o[4][3] = dbg;
                // Debug bits 21-23 sweep the sky distance in the legacy A/B shader (7: clear depth only).
                const SKY: [f32; 8] = [GOD_SKY_DIST, 1.0e4, 2.0e4, 5.0e4, 1.0e5, 2.0e5, 5.0e5, f32::INFINITY];
                o[4][0] = SKY[((self.debug_bits >> 21) & 7) as usize];
                let on = if dbg > 0.0 { 2.0 } else { 1.0 };
                blocks[5][14][3] = on;
                blocks[7][14][3] = on;
                if self.post_leg.is_some() {
                    let fade = god_fade();
                    blocks[5][13] = fade;
                    blocks[7][13] = fade;
                }
            }
            blocks.push(o);
        }
        if let Some(frame) = &motion {
            let offset = self.depth_sample_offset();
            frame.write_post(&mut blocks[5], offset);
            frame.write_post(&mut blocks[7], offset);
        }
        if pause_step == crate::pause::PauseStep::Fill {
            // The blur's width is the fitted sigma (8 px at 720 lines), less what the 4x4 box already blurs (variance 15/12 px),
            // in quarter-resolution texels. The vertical pass applies the tint's gain.
            let sg = 8.0 * rh as f32 / 720.0;
            let sg_q = (sg * sg - 15.0 / 12.0).max(1.0).sqrt() / 4.0;
            let radius = (sg_q * 3.0).ceil().clamp(1.0, 24.0);
            blocks[PAUSE_SET0] = blk(ft, [0.0, 0.0], &[], [0.0, 0.0]);
            for (k, (dir, gain)) in [([1.0, 0.0], [1.0, 1.0, 1.0]), ([0.0, 1.0], [1.60, 1.58, 1.00])].into_iter().enumerate() {
                let mut o = blk(qt, dir, &[], [0.0, 0.0]);
                o[5] = [sg_q, radius, 0.0, 0.0];
                o[6] = [gain[0], gain[1], gain[2], 0.0];
                blocks[PAUSE_SET0 + 1 + k] = o;
            }
        }
        // B-277(e): the passes that write the output (composite, copy, the linear composite or the last post material) add the outline from the
        // mask when this frame drew one: taps[5].w = 1 (2: show the mask).
        let outline_on = self.outline_active();
        if outline_on {
            let mode = self.knobs.outline as f32;
            blocks[5][15][3] = mode;
            blocks[6][15][3] = mode;
            if !mats.is_empty() {
                // B-336: the port marks the pawn in the scene, so the post materials see it: the outline goes into the
                // linear composite (block 7), and a material that replaces the scene (the death screen's clouds) covers
                // it. BOTS_N1_OUTLINE_UNDER_UI=0: the last material's output, over everything.
                if self.knobs.outline_early {
                    blocks[7][15][3] = mode;
                } else {
                    blocks[8 + mats.len() - 1][15][3] = mode;
                }
            }
        }
        {
            let inst: Vec<u8> = bytemuck::cast_slice(&self.gpu_insts).to_vec();
            let iw: Vec<u8> = bytemuck::cast_slice(&inst_words).to_vec();
            let b = self.slots[si].buf.bytes();
            let put = |b: &mut [u8], at: u64, src: &[u8]| {
                b[at as usize..at as usize + src.len()].copy_from_slice(src)
            };
            globals.vol_n[1] = self.near; // B-327: the scene shader linearises the depth buffer with it
            globals.vol_n[2] = if self.dbg_soft { 1.0 } else { 0.0 };
            globals.vol_n[3] = if self.dbg_planar { 1.0 } else { 0.0 };
            globals.tune2[3] = if self.knobs.shadow_apply { self.shadows.frame.len() as f32 } else { 0.0 };
            // B-244 debug A/B: bit 2 shows the lighting alone (`BOTS_N1_ENVP=irr`), bit 3 drops the modulated shadows,
            // bit 4 the dynamic lights (gain 0).
            if self.debug_bits & 4 != 0 {
                globals.tune[3] = 2.0;
            }
            if self.debug_bits & 8 != 0 {
                globals.tune2[3] = 0.0;
            }
            if self.debug_bits & 16 != 0 {
                globals.tune3[2] = 0.0;
            }
            // B-244 flags (scene.wgsl `amb_up.w`); debug bits 5, 6 and 7 turn each off for a paired A/B (224: all).
            let post = self.knobs.dyn_post && self.debug_bits & 32 == 0;
            let lv = self.knobs.dyn_lightvec && self.debug_bits & 64 == 0;
            let spec = self.knobs.dyn_spec && self.debug_bits & 128 == 0;
            // B-245 flag bit 3: light-environment key specular as the port's directional pass (debug bit 9, 512, off).
            let env_spec = self.knobs.env_spec && self.debug_bits & 512 == 0;
            // B-261 flag bit 4: tangent-space ReflectionVector (debug bit 12, 4096, off).
            let refl_ts = self.knobs.refl_ts && self.debug_bits & 4096 == 0;
            // B-277 flag bit 5: tangent-space view for a Fresnel's Normal input (debug bit 13, 8192, off).
            let fresnel_ts = self.knobs.fresnel_ts && self.debug_bits & 8192 == 0;
            // B-328 flag bit 6: the lights that reach dynamic objects (`dsky_*`, the sun) in place of the all-skies
            // hemisphere + sun for every lightless instance; debug bit 14 (16384) turns it off.
            let dyn_sky = self.knobs.dyn_sky && self.debug_bits & 16384 == 0;
            globals.amb_up[3] = (post as u32
                | (lv as u32) << 1
                | (spec as u32) << 2
                | (env_spec as u32) << 3
                | (refl_ts as u32) << 4
                | (fresnel_ts as u32) << 5
                | (dyn_sky as u32) << 6) as f32;
            put(b, GLOBALS_AT, bytemuck::bytes_of(&globals));
            for (k, blk) in blocks.iter().enumerate() {
                put(b, POST_AT + POST_STRIDE * k as u64, bytemuck::cast_slice(blk));
            }
            if self.hdr_output {
                put(b, GAMMA_AT, bytemuck::cast_slice(&self.hdr_settings.gamma_ramp));
            }
            put(b, inst_at, &inst);
            put(b, idyn_at, &iw);
            put(b, lights_at, &lw);
            put(b, envs_at, &ew);
            put(b, bones_at, bytemuck::cast_slice(&skin.bones));
            if let Some(frame) = &motion {
                put(b, bones_at + skin.bones.len() as u64 * 64, bytemuck::cast_slice(&frame.previous_bones));
            }
            put(b, shadows_at, bytemuck::cast_slice(&self.shadows.frame));
        }
        self.laps.lap("globals_put");
        // Set 0: offsets move with the counts, so it is rewritten every frame (the slot's last use has completed).
        {
            let s = &self.slots[si];
            let bi = |offset: u64, range: u64| {
                [vk::DescriptorBufferInfo {
                    buffer: s.buf.buffer,
                    offset,
                    range,
                }]
            };
            let infos = [
                bi(GLOBALS_AT, std::mem::size_of::<Globals>() as u64),
                bi(inst_at, idyn_at - inst_at),
                [vk::DescriptorBufferInfo {
                    buffer: self.light.buffer,
                    offset: 0,
                    range: vk::WHOLE_SIZE,
                }],
                bi(lights_at, envs_at - lights_at),
                bi(idyn_at, lights_at - idyn_at),
                bi(envs_at, bones_at - envs_at),
                bi(bones_at, shadows_at - bones_at),
                bi(shadows_at, shadows_end - shadows_at),
            ];
            let writes: Vec<vk::WriteDescriptorSet> = infos
                .iter()
                .enumerate()
                .map(|(k, info)| {
                    vk::WriteDescriptorSet::default()
                        .dst_set(s.set)
                        .dst_binding(k as u32)
                        .descriptor_type(if k == 0 {
                            vk::DescriptorType::UNIFORM_BUFFER
                        } else {
                            vk::DescriptorType::STORAGE_BUFFER
                        })
                        .buffer_info(info)
                })
                .collect();
            let simg = [vk::DescriptorImageInfo {
                sampler: vk::Sampler::null(),
                image_view: self.shadows.array_view,
                image_layout: vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            }];
            let ssmp = [vk::DescriptorImageInfo {
                sampler: self.shadows.sampler,
                image_view: vk::ImageView::null(),
                image_layout: vk::ImageLayout::UNDEFINED,
            }];
            let msmp = [vk::DescriptorImageInfo { sampler: material_sampler, ..Default::default() }];
            let mut writes = writes;
            let dimg = [vk::DescriptorImageInfo {
                sampler: vk::Sampler::null(),
                image_view: self.depth.as_ref().unwrap().view,
                image_layout: vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            }];
            let dest = [vk::DescriptorImageInfo::default()
                .image_view(self.destc.as_ref().unwrap().view)
                .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)];
            writes.push(vk::WriteDescriptorSet::default().dst_set(s.set).dst_binding(12)
                .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&dest));
            writes.push(
                vk::WriteDescriptorSet::default()
                    .dst_set(s.set)
                    .dst_binding(10)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&dimg),
            );
            writes.push(
                vk::WriteDescriptorSet::default()
                    .dst_set(s.set)
                    .dst_binding(8)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&simg),
            );
            writes.push(
                vk::WriteDescriptorSet::default()
                    .dst_set(s.set)
                    .dst_binding(9)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&ssmp),
            );
            writes.push(
                vk::WriteDescriptorSet::default()
                    .dst_set(s.set)
                    .dst_binding(11)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&msmp),
            );
            unsafe { self.device.update_descriptor_sets(&writes, &[]) };
        }
        self.laps.lap("desc_set0");
        // Post sets: (uniform block, source, bloom, bloom2) per pass; binding 5 is the depth buffer.
        {
            let hdr = self.hdr.as_ref().unwrap().view;
            let graded_v = self.graded.as_ref().unwrap().view;
            let scene_orig = if grade_on { graded_v } else { hdr };
            // The scene the bloom and composite read: the damage pass's output when it runs first (it writes the full-res
            // target the grade no longer needs, or the spare one).
            let pre_dst = if grade_on { hdr } else { graded_v };
            let scene = if damage_pre.is_some() { pre_dst } else { scene_orig };
            let dv = self.depth.as_ref().unwrap().view;
            let [q0, q1, q2] = self.bloom.as_ref().map(|x| [x[0].view, x[1].view, x[2].view]).unwrap();
            let bloom_b = if bloom_blur_on { q2 } else { q0 };
            let gv = self.god.as_ref().unwrap().view;
            let gmv = self.god_mask.as_ref().unwrap().view;
            let mut pause_src = None;
            let mut srcs = vec![
                (hdr, q0, q0),   // grade
                (scene, q0, q0), // down -> q0
                (q0, q0, q0),    // blur A h -> q1
                (q1, q1, q1),    // blur A v -> q0
                (q0, q0, q0),    // blur B v -> q2
                (scene, q0, bloom_b), // composite
                (scene, q0, bloom_b), // copy
            ];
            if !mats.is_empty() {
                // B-266: the linear composite reads the scene and writes the other full-res target; the material
                // passes ping-pong between the two, the last writing the output.
                let other = if damage_pre.is_some() { scene_orig } else { pre_dst };
                srcs.push((scene, q0, bloom_b));
                let mut cur = other;
                for (j, (_, _, ids, _)) in mats.iter().enumerate() {
                    let mut t0 = self.tex_view(ids[0], TEX_BLACK);
                    if Some(j) == pause_idx {
                        // The backdrop pass reads the blur (bloom binding) and, on the frame that makes it, its source is `cur`.
                        t0 = self.pause_rt.as_ref().unwrap().view;
                        pause_src = Some(cur);
                    }
                    srcs.push((cur, t0, self.tex_view(ids[1], TEX_BLACK)));
                    cur = if cur == other { scene } else { other };
                }
            }
            if mats.is_empty() {
                // Only the pre-pass (if any) follows set 6: its block sits at index 8, and set 7 is unused.
                // The god-rays set (B-307) stays the last one, after the padding below.
                srcs.push((scene, q0, bloom_b));
            }
            if let Some((_, _, ids, _)) = &damage_pre {
                srcs.push((scene_orig, self.tex_view(ids[0], TEX_BLACK), self.tex_view(ids[1], TEX_BLACK)));
            }
            // The last post set reads the sky mask at binding 8. The composite reads the resulting ray texture.
            while srcs.len() < POST_PASSES - 1 {
                srcs.push((q0, q0, q0));
            }
            if let (Some(from), true) = (pause_src, pause_step == crate::pause::PauseStep::Fill) {
                // #56: the blur's three passes read the frame, then the quarter-resolution copy (q1), then the horizontal blur
                // (q0); their other bindings repeat the source, which is in the read layout while each one writes another image.
                srcs[PAUSE_SET0] = (from, from, from);
                srcs[PAUSE_SET0 + 1] = (q1, q1, q1);
                srcs[PAUSE_SET0 + 2] = (q0, q0, q0);
            }
            srcs.push((scene, q0, q0));
            let s = &self.slots[si];
            let gamma = [vk::DescriptorBufferInfo {
                buffer: s.buf.buffer,
                offset: GAMMA_AT,
                range: 1024,
            }];
            for (k, (src, bl, bl2)) in srcs.iter().enumerate() {
                let ub = [vk::DescriptorBufferInfo {
                    buffer: s.buf.buffer,
                    offset: POST_AT + POST_STRIDE * k as u64,
                    range: POST_SIZE,
                }];
                let smp = [vk::DescriptorImageInfo {
                    sampler: self.post_sampler,
                    image_view: vk::ImageView::null(),
                    image_layout: vk::ImageLayout::UNDEFINED,
                }];
                let wrap = [vk::DescriptorImageInfo {
                    sampler: material_sampler,
                    image_view: vk::ImageView::null(),
                    image_layout: vk::ImageLayout::UNDEFINED,
                }];
                let img = |v| {
                    [vk::DescriptorImageInfo {
                        sampler: vk::Sampler::null(),
                        image_view: v,
                        image_layout: vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                    }]
                };
                let (i1, i2, i3) = (img(*src), img(*bl), img(*bl2));
                let i4 = [vk::DescriptorImageInfo {
                    sampler: vk::Sampler::null(),
                    image_view: dv,
                    image_layout: vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                }];
                let set = s.post_sets[k];
                let i5 = img(self.outline_mask.as_ref().map_or(*src, |m| m.view));
                let i6 = img(if k == POST_PASSES - 1 { gmv } else { gv });
                let vel = if (k == 5 || k == 7) && motion.as_ref().is_some_and(motion::Frame::objects) {
                    self.motion.image().unwrap().view
                } else {
                    *src
                };
                let i7 = img(vel);
                let writes = [
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(10)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i7),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(9)
                        .descriptor_type(vk::DescriptorType::UNIFORM_BUFFER)
                        .buffer_info(&gamma),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(8)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i6),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(7)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i5),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(0)
                        .descriptor_type(vk::DescriptorType::UNIFORM_BUFFER)
                        .buffer_info(&ub),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(1)
                        .descriptor_type(vk::DescriptorType::SAMPLER)
                        .image_info(&smp),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(2)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i1),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(3)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i2),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(4)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i3),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(5)
                        .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                        .image_info(&i4),
                    vk::WriteDescriptorSet::default()
                        .dst_set(set)
                        .dst_binding(6)
                        .descriptor_type(vk::DescriptorType::SAMPLER)
                        .image_info(&wrap),
                ];
                unsafe { self.device.update_descriptor_sets(&writes, &[]) };
            }
        }
        self.laps.lap("desc_post");
        // Particles (B-186): globals and instances into this slot's buffer.
        let pf = std::mem::take(&mut self.pframe);
        let pg_sprites = pf.has_sprites();
        // B-327: draws of materials that read the scene depth (soft edges) need the read-only-depth pass too.
        let late_pass = pg_sprites || self.draws.iter().any(|dr| dr.key.soft);
        let pg_meshes = pf.has_meshes();
        if pg_sprites || pg_meshes {
            self.pg_stage(si, &pf, view_proj, eye, rw, rh, material_sampler)?;
        }
        self.laps.lap("pg_stage");
        // Trees (B-187).
        let tf = std::mem::take(&mut self.tframe);
        self.tg_stage(si, &tf, &globals, &pf, material_sampler)?;
        self.laps.lap("tg_stage");
        // Pipelines are built by the startup step and the workers; this frame draws what is ready.
        self.pipe_pending = self.store.backlog() as u32;
        let mut bounds = distortion::enabled().then(|| distortion::Bounds::new(view_proj, rw, rh));
        let particle_distortion = self.pg_resolve(&pf, bounds.as_mut());
        let scene_distortion = bounds.as_mut().is_some_and(|b| self.resolve_distortion_pipes(b));
        let distortion = if let Some(rect) = bounds.and_then(|b| b.rect(rw, rh)) {
            let (pipe, set) = self.prepare_distortion(si, rw, rh)?;
            Some((rect, pipe, set))
        } else {
            None
        };
        let mesh_dest = self.draws.iter().any(|dr| self.materials[dr.mat as usize].dest);
        let pg_dest = self.pg_needs_dest(&pf);
        let copy_for_translucency = mesh_dest || pg_dest;
        self.tg_pipelines(&tf);
        self.laps.lap("pg_tg_pipes");
        let pre_fs = damage_pre.as_ref().map(|m| m.0);
        let mat_fs: Vec<&'static str> = mats.iter().map(|m| m.0).collect();
        let pause_fill = pause_step == crate::pause::PauseStep::Fill;
        let set_n = self.post_set(false, motion.is_some(), pre_fs, pause_fill, &mat_fs)?;
        // The A/B feature `post` runs variant A with the previous post.wgsl's pipelines.
        let set_leg = if self.post_leg.is_some() { Some(self.post_set(true, false, pre_fs, pause_fill, &mat_fs)?) } else { None };
        self.laps.lap("post_pipe");

        // B-189: shadow depth passes (before the scene pass samples them).
        let set0 = self.slots[si].set;
        if let Some(g) = self.gprof.as_mut() {
            g.begin(&self.device, cmd);
        }
        st.draws += self.record_shadows(cmd, set0);
        self.laps.lap("record_shadows");
        if let Some(g) = &self.gprof {
            g.mark(&self.device, cmd, 1);
        }

        // Same-frame A/B (`crate::ab`): on a chosen frame the scene and post run three times from this one frame state
        // (A and B into offscreen targets, then the shipping path into the host's target). Otherwise one pass, as ever.
        let ab_frame = self.ab_begin(target, serial);
        let ab_push = crate::ab::enabled();
        let ab_passes = if ab_frame.is_some() { 3 } else { 1 };
        let st_before = st;
        let d = &self.device;
        let hdr = self.hdr.as_ref().unwrap();
        let depth = self.depth.as_ref().unwrap();
        let bloom = self.bloom.as_ref().unwrap();
        let graded = self.graded.as_ref().unwrap();
        let color = vk::ImageAspectFlags::COLOR;
        let barrier = |stage_src, stage_dst, b: &[vk::ImageMemoryBarrier]| unsafe {
            d.cmd_pipeline_barrier(cmd, stage_src, stage_dst, vk::DependencyFlags::empty(), &[], &[], b)
        };
        let frag = vk::PipelineStageFlags::FRAGMENT_SHADER;
        let cao = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT;
        let tests =
            vk::PipelineStageFlags::EARLY_FRAGMENT_TESTS | vk::PipelineStageFlags::LATE_FRAGMENT_TESTS;
        let to_att = |img| {
            layout_barrier(
                img,
                color,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL,
                vk::AccessFlags::empty(),
                vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
            )
        };
        let to_read = |img| {
            layout_barrier(
                img,
                color,
                vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL,
                vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
                vk::AccessFlags::SHADER_READ,
            )
        };
        let viewport = |x: f32, y: f32, w: u32, h: u32| unsafe {
            d.cmd_set_viewport(
                cmd,
                0,
                &[vk::Viewport {
                    x,
                    y,
                    width: w as f32,
                    height: h as f32,
                    min_depth: 0.0,
                    max_depth: 1.0,
                }],
            );
        };
        let full = |w, h| vk::Rect2D {
            offset: vk::Offset2D { x: 0, y: 0 },
            extent: vk::Extent2D {
                width: w,
                height: h,
            },
        };
        for ab_pass in 0..ab_passes {
        // Which variant this pass renders (None: the host's target), and what the shaders' push constant says.
        let which = ab_frame.as_ref().and_then(|f| (ab_pass < 2).then_some(ab_pass ^ usize::from(f.swap)));
        let ab_flags = match (&ab_frame, which) {
            (Some(f), Some(i)) => Some(f.flags[i]),
            _ => ab_push.then(|| crate::ab::config().map_or(0, |c| c.flags_ship)),
        };
        // Feature `post`: this variant draws with the previous post.wgsl's pipelines.
        let leg_arm = ab_flags.is_some_and(|f| f & crate::ab::POST_LEGACY != 0) && set_leg.is_some();
        let PostSet { god: p_god, grade: p_grade, down: p_down, blur: p_blur, comp: p_comp, copy: p_copy, pre: p_pre, pause: p_pause, mats: p_mats } =
            if leg_arm { set_leg.clone().unwrap() } else { set_n.clone() };
        let tgt = match (&ab_frame, which) {
            (Some(f), Some(i)) => Target { view: f.views[i], layout: vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL, ..*target },
            _ => *target,
        };
        if ab_pass > 0 {
            st = st_before;
        }
        if let (Some(f), Some(i)) = (&ab_frame, which) {
            self.ab_stamp(cmd, f, i, 0, ab_pass == 0);
        }
        unsafe {
            if let (Some(f), Some(i)) = (&ab_frame, which) {
                barrier(frag | cao | vk::PipelineStageFlags::TRANSFER, cao, &[to_att(f.images[i])]);
            }
            // ---- scene -> HDR
            let msaa = self.msaa.is_some();
            barrier(if msaa { frag | cao } else { frag }, cao, &[to_att(hdr.image)]);
            // Source includes the fragment stage: the last frame's sprite pass and post chain sample this depth
            // (write-after-read; the layout change from UNDEFINED discards and rewrites it).
            let (depth_stages, resolve_write) = if msaa {
                (tests | cao, vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
            } else {
                (tests, vk::AccessFlags::empty())
            };
            barrier(
                depth_stages | frag,
                depth_stages,
                &[layout_barrier(
                    depth.image,
                    vk::ImageAspectFlags::DEPTH,
                    vk::ImageLayout::UNDEFINED,
                    vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL,
                    vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE | resolve_write,
                    vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_READ
                        | vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE | resolve_write,
                )],
            );
            // The post chain samples depth (the grade's sky clamp and DOF), so the scene pass stores
            // it whenever the post chain runs; with DONT_CARE its contents afterwards are undefined (B-313 found the
            // RTX 3090 keeping them anyway). Debug bit 20 (1048576) puts back the old rule (stored only for the sprite
            // pass or the outline) for an A/B.
            let depth_kept = ao_on || late_pass || copy_for_translucency || distortion.is_some()
                || outline_on || motion.is_some() || (post_on && self.debug_bits & 1048576 == 0);
            let cc = target.clear.unwrap_or([0.0, 0.0, 0.0, 1.0]);
            let clear = [
                srgb_to_linear(cc[0]),
                srgb_to_linear(cc[1]),
                srgb_to_linear(cc[2]),
                1.0,
            ];
            let catt = [vk::RenderingAttachmentInfo::default()
                .image_view(hdr.view)
                .image_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)
                .load_op(vk::AttachmentLoadOp::CLEAR)
                .store_op(vk::AttachmentStoreOp::STORE)
                .clear_value(vk::ClearValue {
                    color: vk::ClearColorValue { float32: clear },
                })];
            let datt = vk::RenderingAttachmentInfo::default()
                .image_view(depth.view)
                .image_layout(vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL)
                .load_op(vk::AttachmentLoadOp::CLEAR)
                .store_op(if depth_kept {
                    vk::AttachmentStoreOp::STORE
                } else {
                    vk::AttachmentStoreOp::DONT_CARE
                })
                .clear_value(vk::ClearValue {
                    depth_stencil: vk::ClearDepthStencilValue {
                        depth: 0.0,
                        stencil: 0,
                    },
                });
            let (scene_color, scene_depth) = if let Some([color_ms, depth_ms]) = &self.msaa {
                barrier(cao, cao, &[to_att(color_ms.image)]);
                barrier(cao | tests, cao | tests, &[layout_barrier(
                    depth_ms.image, vk::ImageAspectFlags::DEPTH, vk::ImageLayout::UNDEFINED,
                    vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL, vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE,
                    vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE | vk::AccessFlags::COLOR_ATTACHMENT_READ,
                )]);
                (
                    catt[0].image_view(color_ms.view).store_op(vk::AttachmentStoreOp::DONT_CARE)
                        .resolve_mode(vk::ResolveModeFlags::AVERAGE).resolve_image_view(hdr.view)
                        .resolve_image_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL),
                    datt.image_view(depth_ms.view).store_op(vk::AttachmentStoreOp::DONT_CARE)
                        .resolve_mode(vk::ResolveModeFlags::SAMPLE_ZERO).resolve_image_view(depth.view)
                        .resolve_image_layout(vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL),
                )
            } else {
                (catt[0], datt)
            };
            d.cmd_begin_rendering(
                cmd,
                &vk::RenderingInfo::default()
                    .render_area(full(rw, rh))
                    .layer_count(1)
                    .color_attachments(&[scene_color])
                    .depth_attachment(&scene_depth),
            );
            viewport(0.0, 0.0, rw, rh);
            d.cmd_set_scissor(cmd, 0, &[full(rw, rh)]);
            // B-327: soft edges need the depth side of the framebuffer bound read-only. DestColor also needs
            // a snapshot of everything already drawn. The distortion fill only evaluates the offset graph.
            let record_scene = |draws: &[Draw], pass: ScenePass, st: &mut FrameStats| {
                let (mut cur_key, mut cur_mat, mut cur_lm, mut cur_mesh) =
                    (None, u32::MAX, vk::DescriptorSet::null(), (false, u32::MAX));
                let mut cur_layout = vk::PipelineLayout::null();
                let mut cur_pipe = vk::Pipeline::null();
                for dr in draws {
                    let mat = &self.materials[dr.mat as usize];
                    let mut sk = match pass {
                        ScenePass::Distortion if mat.distortion => Self::distortion_key(&dr.key, self.dyn_cull),
                        ScenePass::Main if !mat.dest && !dr.key.soft => Self::scene_key(&dr.key, self.dyn_cull),
                        ScenePass::SoftEdges if !mat.dest && dr.key.soft => Self::scene_key(&dr.key, self.dyn_cull),
                        ScenePass::SceneColor if mat.dest => Self::scene_key(&dr.key, self.dyn_cull),
                        _ => continue,
                    };
                    // Same-frame A/B `litpipe`: A draws every static draw with the `fs` entry (the one pipeline all draws
                    // had before the split), B with the shipping choice.
                    if !sk.distortion && ab_flags.is_some_and(|f| f & crate::ab::LIT_PIPE != 0) && !sk.skin && !sk.masks {
                        // Not built yet: A leaves the draw out, so the comparison shows it instead of passing.
                        sk = SceneKey { masks: true, ..sk };
                    }
                    let Some(&pipe) = self.ready.get(&sk) else { continue };
                    if cur_key != Some(dr.key) {
                        if pipe != cur_pipe {
                            d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
                            cur_pipe = pipe;
                        }
                        if self.dyn_cull {
                            d.cmd_set_cull_mode(
                                cmd,
                                if dr.key.two_sided { vk::CullModeFlags::NONE } else { vk::CullModeFlags::BACK },
                            );
                            d.cmd_set_front_face(
                                cmd,
                                if dr.key.mirrored { vk::FrontFace::CLOCKWISE } else { vk::FrontFace::COUNTER_CLOCKWISE },
                            );
                        }
                        let ntex = self.store.ntex_of(dr.key.shader);
                        let layout = self.store.mat_layout(ntex).map(|l| l.1).unwrap_or(cur_layout);
                        if layout != cur_layout {
                            // Set 0 and 1 have the same layout in every pipeline layout, so they stay bound; binding
                            // again after a layout switch is cheap and keeps validation layers quiet.
                            d.cmd_bind_descriptor_sets(
                                cmd,
                                vk::PipelineBindPoint::GRAPHICS,
                                layout,
                                0,
                                &[self.slots[si].set],
                                &[],
                            );
                            cur_layout = layout;
                            if let Some(f) = ab_flags {
                                d.cmd_push_constants(cmd, layout, vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT, 0, &f.to_ne_bytes());
                            }
                            cur_lm = vk::DescriptorSet::null();
                            cur_mat = u32::MAX;
                        }
                        cur_key = Some(dr.key);
                        st.pipeline_changes += 1;
                    }
                    if cur_lm != dr.lm {
                        d.cmd_bind_descriptor_sets(
                            cmd,
                            vk::PipelineBindPoint::GRAPHICS,
                            cur_layout,
                            1,
                            &[dr.lm],
                            &[],
                        );
                        cur_lm = dr.lm;
                    }
                    if cur_mat != dr.mat {
                        d.cmd_bind_descriptor_sets(
                            cmd,
                            vk::PipelineBindPoint::GRAPHICS,
                            cur_layout,
                            2,
                            &[self.materials[dr.mat as usize].set],
                            &[],
                        );
                        cur_mat = dr.mat;
                        st.bind_changes += 1;
                    }
                    if cur_mesh != (dr.key.skin, dr.mesh) {
                        let m = if dr.key.skin {
                            &self.skin_meshes[dr.mesh as usize]
                        } else {
                            &self.meshes[dr.mesh as usize]
                        };
                        d.cmd_bind_vertex_buffers(cmd, 0, &[m.vbuf.buffer], &[0]);
                        d.cmd_bind_index_buffer(cmd, m.ibuf.buffer, 0, vk::IndexType::UINT32);
                        cur_mesh = (dr.key.skin, dr.mesh);
                    }
                    d.cmd_draw_indexed(cmd, dr.index_count, 1, dr.first_index, 0, dr.instance);
                    st.draws += 1;
                    st.triangles += dr.index_count as u64 / 3;
                }
            };
            // The draw list already puts opaque first.
            // Resolved before any pass that needs single-sample depth.
            let split_scene = ao_on || msaa;
            let opaque_end = if split_scene || distortion.is_some() {
                self.draws.partition_point(|dr| !blended(dr.key.blend))
            } else { self.draws.len() };
            record_scene(&self.draws[..opaque_end], ScenePass::Main, &mut st);
            if let Some(g) = &self.gprof {
                g.mark(d, cmd, 2);
            }
            self.laps.lap("scene_draws");
            if split_scene {
                d.cmd_end_rendering(cmd);
                if msaa {
                    // VK writes both fixed resolves in COLOR_ATTACHMENT_OUTPUT, incl depth.
                    d.cmd_pipeline_barrier(cmd, cao, cao | tests | frag, vk::DependencyFlags::empty(),
                        &[vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
                            .dst_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_READ | vk::AccessFlags::COLOR_ATTACHMENT_WRITE
                                | vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_READ | vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE
                                | vk::AccessFlags::SHADER_READ)], &[], &[]);
                }
                if ao_on {
                    self.record_ao(cmd, si, rw, rh);
                    st.draws += 4;
                }
                // Foliage has a separate fog shader. Keep it and all blended draws outside the AO composite.
                let color_load = [catt[0].load_op(vk::AttachmentLoadOp::LOAD)];
                let depth_load = datt.load_op(vk::AttachmentLoadOp::LOAD);
                d.cmd_begin_rendering(cmd, &vk::RenderingInfo::default().render_area(full(rw, rh)).layer_count(1)
                    .color_attachments(&color_load).depth_attachment(&depth_load));
                viewport(0.0, 0.0, rw, rh);
                d.cmd_set_scissor(cmd, 0, &[full(rw, rh)]);
            }
            if let Some(g) = &self.gprof { g.mark(d, cmd, 3); }
            self.laps.lap("ambient_occlusion");
            st.draws += self.tg_record(cmd, si, &tf);
            if distortion.is_none() && split_scene {
                record_scene(&self.draws[opaque_end..], ScenePass::Main, &mut st);
            }
            if pg_meshes {
                let pass = if distortion.is_some() { ParticlePass::OpaqueMeshes } else { ParticlePass::Meshes };
                st.draws += self.pg_record(cmd, si, &pf, pass);
            }
            d.cmd_end_rendering(cmd);
            self.laps.lap("tg_pg_record");
            if let Some(g) = &self.gprof {
                g.mark(d, cmd, 4);
            }

            let depth_read_only = || layout_barrier(
                depth.image,
                vk::ImageAspectFlags::DEPTH,
                vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL,
                vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE,
                vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_READ | vk::AccessFlags::SHADER_READ,
            );
            let color_load = [catt[0].load_op(vk::AttachmentLoadOp::LOAD)];
            let read_depth = datt.image_layout(vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL)
                .load_op(vk::AttachmentLoadOp::LOAD)
                .store_op(vk::AttachmentStoreOp::NONE);
            let color_load_barrier = || d.cmd_pipeline_barrier(
                cmd, cao, cao, vk::DependencyFlags::BY_REGION,
                &[vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
                    .dst_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_READ | vk::AccessFlags::COLOR_ATTACHMENT_WRITE)],
                &[], &[],
            );
            if let Some((rect, pipe, set)) = distortion {
                // Retail renders distortion against opaque depth, applies it to scene color, then draws translucency.
                let offsets = self.distortion.as_ref().unwrap();
                barrier(cao | tests | frag, cao | tests | frag, &[depth_read_only(), to_att(offsets.image)]);
                let att = [vk::RenderingAttachmentInfo::default()
                    .image_view(offsets.view)
                    .image_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)
                    .load_op(vk::AttachmentLoadOp::CLEAR)
                    .store_op(vk::AttachmentStoreOp::STORE)
                    .clear_value(vk::ClearValue { color: vk::ClearColorValue { float32: [0.0; 4] } })];
                d.cmd_begin_rendering(cmd, &vk::RenderingInfo::default().render_area(rect).layer_count(1)
                    .color_attachments(&att).depth_attachment(&read_depth));
                viewport(0.0, 0.0, rw, rh);
                d.cmd_set_scissor(cmd, 0, &[rect]);
                if scene_distortion {
                    record_scene(&self.draws, ScenePass::Distortion, &mut st);
                }
                if particle_distortion {
                    st.draws += self.pg_record(cmd, si, &pf, ParticlePass::Distortion { meshes: true });
                    st.draws += self.pg_record(cmd, si, &pf, ParticlePass::Distortion { meshes: false });
                }
                d.cmd_end_rendering(cmd);
                barrier(cao, frag, &[to_read(offsets.image)]);
                self.copy_scene_color(cmd, Some(rect));
                d.cmd_begin_rendering(cmd, &vk::RenderingInfo::default().render_area(rect).layer_count(1)
                    .color_attachments(&color_load));
                viewport(0.0, 0.0, rw, rh);
                d.cmd_set_scissor(cmd, 0, &[rect]);
                d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
                d.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, self.post_pipe_layout, 0, &[set], &[]);
                d.cmd_draw(cmd, 3, 1, 0, 0);
                d.cmd_end_rendering(cmd);
                st.draws += 1;
                self.laps.lap("distortion");
            }
            if let Some(g) = &self.gprof {
                g.mark(d, cmd, 11);
            }
            let begin_translucency = || {
                d.cmd_begin_rendering(cmd, &vk::RenderingInfo::default().render_area(full(rw, rh)).layer_count(1)
                    .color_attachments(&color_load).depth_attachment(&read_depth));
                viewport(0.0, 0.0, rw, rh);
                d.cmd_set_scissor(cmd, 0, &[full(rw, rh)]);
            };
            let read_only_depth = distortion.is_some() || late_pass || copy_for_translucency;
            if distortion.is_none() && read_only_depth {
                barrier(cao | tests, tests | frag, &[depth_read_only()]);
            }
            if distortion.is_some() || late_pass {
                color_load_barrier();
                begin_translucency();
                if distortion.is_some() {
                    record_scene(&self.draws[opaque_end..], ScenePass::Main, &mut st);
                    if pg_meshes {
                        st.draws += self.pg_record(cmd, si, &pf, ParticlePass::BlendedMeshes);
                    }
                }
                record_scene(&self.draws, ScenePass::SoftEdges, &mut st);
                if pg_sprites {
                    st.draws += self.pg_record(cmd, si, &pf, ParticlePass::Sprites { dest: false });
                }
                d.cmd_end_rendering(cmd);
            }
            if copy_for_translucency {
                // Snapshot the scene once after distortion and ordinary translucency.
                self.copy_scene_color(cmd, None);
                begin_translucency();
                if mesh_dest {
                    record_scene(&self.draws, ScenePass::SceneColor, &mut st);
                }
                if pg_dest {
                    st.draws += self.pg_record(cmd, si, &pf, ParticlePass::Sprites { dest: true });
                }
                d.cmd_end_rendering(cmd);
            }
            if outline_on {
                // B-277(e): the marked pawns into the R8 mask, tested against the scene depth (read-only).
                if !read_only_depth {
                    barrier(cao | tests, tests | frag, &[depth_read_only()]);
                }
                let mask_img = self.outline_mask.as_ref().unwrap().image;
                barrier(frag, cao, &[to_att(mask_img)]);
                st.draws += self.record_outline(cmd, set0, rw, rh);
                barrier(cao, frag, &[to_read(mask_img)]);
            }
            barrier(cao, frag, &[to_read(hdr.image)]);
            if let Some(g) = &self.gprof {
                g.mark(d, cmd, 5);
            }

            // ---- post
            let pass = |view: vk::ImageView,
                        layout: vk::ImageLayout,
                        rect: vk::Rect2D,
                        pipe: vk::Pipeline,
                        set: vk::DescriptorSet| {
                let att = [vk::RenderingAttachmentInfo::default()
                    .image_view(view)
                    .image_layout(layout)
                    .load_op(vk::AttachmentLoadOp::DONT_CARE)
                    .store_op(vk::AttachmentStoreOp::STORE)];
                d.cmd_begin_rendering(
                    cmd,
                    &vk::RenderingInfo::default()
                        .render_area(rect)
                        .layer_count(1)
                        .color_attachments(&att),
                );
                viewport(
                    rect.offset.x as f32,
                    rect.offset.y as f32,
                    rect.extent.width,
                    rect.extent.height,
                );
                d.cmd_set_scissor(cmd, 0, &[rect]);
                d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
                d.cmd_bind_descriptor_sets(
                    cmd,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.post_pipe_layout,
                    0,
                    &[set],
                    &[],
                );
                if let Some(f) = ab_flags {
                    d.cmd_push_constants(cmd, self.post_pipe_layout, vk::ShaderStageFlags::FRAGMENT, 0, &f.to_ne_bytes());
                }
                d.cmd_draw(cmd, 3, 1, 0, 0);
                d.cmd_end_rendering(cmd);
            };
            let ps = self.slots[si].post_sets;
            let catt_layout = vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL;
            // The post chain's last pass: the host's target, or the intermediate the filters read (B-054).
            let (dst_view, dst_layout, dst_rect) = match aa_ldr {
                Some((_, v)) => (v, catt_layout, full(rw, rh)),
                None => (tgt.view, tgt.layout, tgt.rect),
            };
            if let Some((img, _)) = aa_ldr {
                barrier(frag, cao, &[to_att(img)]);
            }
            let bq = full(bloom[0].width, bloom[0].height);
            // Depth: attachment (or read-only after the sprite pass) -> sampled by the post chain.
            let dep = layout_barrier(
                depth.image,
                vk::ImageAspectFlags::DEPTH,
                if read_only_depth || outline_on {
                    vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL
                } else {
                    vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL
                },
                vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE,
                vk::AccessFlags::SHADER_READ,
            );
            if post_on {
                let write_depth = tests | if msaa { cao } else { vk::PipelineStageFlags::empty() };
                let mut dep = dep;
                if msaa { dep.src_access_mask |= vk::AccessFlags::COLOR_ATTACHMENT_WRITE; }
                if let Some(frame) = motion.as_ref().filter(|m| m.objects() && !leg_arm) {
                    let image = self.motion.image().unwrap().image;
                    dep.dst_access_mask |= vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_READ;
                    barrier(write_depth | frag, tests | frag | cao, &[dep, to_att(image)]);
                    st.draws += self.record_velocity(cmd, set0, frame, full(rw, rh));
                    barrier(cao, frag, &[to_read(image)]);
                } else {
                    barrier(write_depth, frag, &[dep]);
                }
                if let Some(g) = &self.gprof { g.mark(d, cmd, 12); }
                if grade_on {
                    barrier(frag, cao, &[to_att(graded.image)]);
                    pass(graded.view, catt_layout, full(rw, rh), p_grade, ps[0]);
                    barrier(cao, frag, &[to_read(graded.image)]);
                }
                // The scene the bloom and the composite read, and the target the other passes ping-pong with.
                let (scene_rt, other_rt) = match (grade_on, p_pre.is_some()) {
                    (true, false) => (graded, hdr),
                    (false, false) => (hdr, graded),
                    (true, true) => (hdr, graded),
                    (false, true) => (graded, hdr),
                };
                if let Some(pipe) = p_pre {
                    // B-292: damage first, from the scene before the bloom (the grade's output, or the raw scene).
                    barrier(frag, cao, &[to_att(scene_rt.image)]);
                    pass(scene_rt.view, catt_layout, full(rw, rh), pipe, ps[8 + mats.len()]);
                    barrier(cao, frag, &[to_read(scene_rt.image)]);
                }
                if blur_on {
                    barrier(frag, cao, &[to_att(bloom[0].image)]);
                    pass(bloom[0].view, catt_layout, bq, p_down, ps[1]);
                    barrier(cao, frag | cao, &[to_read(bloom[0].image), to_att(bloom[1].image)]);
                    pass(bloom[1].view, catt_layout, bq, p_blur, ps[2]);
                    barrier(cao | frag, frag | cao, &[to_read(bloom[1].image), to_att(bloom[0].image)]);
                    pass(bloom[0].view, catt_layout, bq, p_blur, ps[3]);
                    if bloom_blur_on {
                        barrier(cao | frag, frag | cao, &[to_read(bloom[0].image), to_att(bloom[2].image)]);
                        pass(bloom[2].view, catt_layout, bq, p_blur, ps[4]);
                        barrier(cao, frag, &[to_read(bloom[2].image)]);
                    } else {
                        barrier(cao, frag, &[to_read(bloom[0].image)]);
                    }
                } else {
                    // The composite shader binds q0 even with blur off (its use is behind a uniform branch), but it
                    // must be in the descriptor's layout: validation's VUID-vkCmdDraw-None-09600.
                    let ro = |img| {
                        layout_barrier(
                            img,
                            color,
                            vk::ImageLayout::UNDEFINED,
                            vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                            vk::AccessFlags::empty(),
                            vk::AccessFlags::SHADER_READ,
                        )
                    };
                    barrier(frag, frag, &[ro(bloom[0].image)]);
                }
                {
                    // B-307: the rays into their own 128x128 target, read by the composite (binding 8; in the sampled
                    // layout even when the pass didn't run, as the bloom targets above).
                    let god_rt = self.god.as_ref().unwrap();
                    if god_on {
                        if !leg_arm {
                            self.record_god_mask(cmd, set0, ab_flags.unwrap_or(0));
                        }
                        barrier(frag, cao, &[to_att(god_rt.image)]);
                        pass(god_rt.view, catt_layout, full(GOD_GRID, GOD_GRID), p_god, ps[POST_PASSES - 1]);
                        barrier(cao, frag, &[to_read(god_rt.image)]);
                    } else {
                        let ro = layout_barrier(
                            god_rt.image,
                            color,
                            vk::ImageLayout::UNDEFINED,
                            vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                            vk::AccessFlags::empty(),
                            vk::AccessFlags::SHADER_READ,
                        );
                        barrier(frag, frag, &[ro]);
                    }
                }
                if mats.is_empty() {
                    pass(dst_view, dst_layout, dst_rect, p_comp, ps[5]);
                    if let Some(g) = &self.gprof {
                        g.mark(d, cmd, 6);
                    }
                } else {
                    // B-266: linear composite into the full-res target the composite doesn't read, then each post
                    // material, ping-ponging; the last writes the output with the gamma and screen fade.
                    barrier(frag, cao, &[to_att(other_rt.image)]);
                    pass(other_rt.view, catt_layout, full(rw, rh), p_mats[0], ps[7]);
                    barrier(cao, frag, &[to_read(other_rt.image)]);
                    if let Some(g) = &self.gprof {
                        g.mark(d, cmd, 6);
                    }
                    let (mut cur, mut next) = (other_rt, scene_rt); // read, write
                    for j in 0..mats.len() {
                        if let (Some((p_pdown, p_pblur)), Some(prt), true) = (p_pause, self.pause_rt.as_ref(), Some(j) == pause_idx) {
                            // #56: the backdrop's blur, once: 4x4 box of the frame into q1, the horizontal blur into q0, the
                            // vertical blur (with the tint's gain) into `pause_rt`, which then stays in the read layout.
                            barrier(frag, cao, &[to_att(bloom[1].image)]);
                            pass(bloom[1].view, catt_layout, bq, p_pdown, ps[PAUSE_SET0]);
                            barrier(cao | frag, frag | cao, &[to_read(bloom[1].image), to_att(bloom[0].image)]);
                            pass(bloom[0].view, catt_layout, bq, p_pblur, ps[PAUSE_SET0 + 1]);
                            barrier(cao | frag, frag | cao, &[to_read(bloom[0].image), to_att(prt.image)]);
                            pass(prt.view, catt_layout, bq, p_pblur, ps[PAUSE_SET0 + 2]);
                            barrier(cao, frag, &[to_read(prt.image)]);
                        }
                        let (pipe, set) = (p_mats[j + 1], ps[8 + j]);
                        if j + 1 == mats.len() {
                            pass(dst_view, dst_layout, dst_rect, pipe, set);
                        } else {
                            barrier(frag, cao, &[to_att(next.image)]);
                            pass(next.view, catt_layout, full(rw, rh), pipe, set);
                            barrier(cao, frag, &[to_read(next.image)]);
                            std::mem::swap(&mut cur, &mut next);
                        }
                    }
                }
            } else {
                if let Some(g) = &self.gprof { g.mark(d, cmd, 12); }
                pass(dst_view, dst_layout, dst_rect, p_copy, ps[6]);
                if let Some(g) = &self.gprof {
                    g.mark(d, cmd, 6);
                }
            }
            if let Some(g) = &self.gprof {
                g.mark(d, cmd, 7);
            }
            if let Some((img, _)) = aa_ldr {
                barrier(cao, frag, &[to_read(img)]);
                let subs = self.aa_record(cmd, &tgt, aa_plan);
                if let (Some(g), false) = (&self.gprof, subs) {
                    g.mark(d, cmd, 9);
                    g.mark(d, cmd, 10);
                }
            } else if let Some(g) = &self.gprof {
                g.mark(d, cmd, 9);
                g.mark(d, cmd, 10);
            }
            if let Some(g) = &self.gprof {
                g.mark(d, cmd, 8);
            }
            if let (Some(f), Some(i)) = (&ab_frame, which) {
                if f.time.is_some() {
                    self.ab_stamp(cmd, f, i, 1, false);
                } else {
                    self.ab_copy_out(cmd, f, i);
                }
            }
        }
        }
        self.laps.lap("post_pass");
        st.record_ms = t0.elapsed().as_secs_f32() * 1000.0;
        self.laps.report(
            "Renderer::record",
            st.record_ms,
            &format!(
                "(draws {} insts {} meshes {} mats {} slots {})",
                self.draws.len(),
                self.gpu_insts.len(),
                self.meshes.len(),
                self.materials.len(),
                self.slots.len()
            ),
        );
        self.stats = st;
        Ok(st)
    }

    /// Records pending texture copies into `cmd` on a frame without a scene (loading screen, preload hold). Same
    /// serial rules as `record`; returns the copies recorded.
    pub fn upload(&mut self, cmd: vk::CommandBuffer, serial: u64, completed: u64) -> Result<u32> {
        if serial < self.last_serial {
            bail!("serial {serial} before {}", self.last_serial);
        }
        self.retire(completed);
        let n = self.flush_uploads(cmd, serial);
        self.last_serial = serial;
        if self.knobs.light_grow {
            // B-264: the words this level's lights appended go to the GPU on loading frames, not all in the first scene frame.
            self.sync_light(cmd)?;
        }
        Ok(n)
    }

    /// Texture copies waiting for a command buffer, and the staging bytes they hold.
    pub fn pending_uploads(&self) -> (u32, u64) {
        (self.pending.len() as u32, self.pending.iter().map(|u| u.staging.cap).sum())
    }

    /// Uploads a skinned mesh (vertices with mesh bone indices); returns its id for `SkinDraw::mesh`.
    pub fn add_skin_mesh(&mut self, verts: &[SkinVertex], indices: &[u32]) -> Result<u32> {
        let vb: &[u8] = bytemuck::cast_slice(verts);
        let ib: &[u8] = bytemuck::cast_slice(indices);
        let mut vbuf = self.buffer(
            vb.len() as u64,
            vk::BufferUsageFlags::VERTEX_BUFFER,
            "n1 skin vertices",
        )?;
        vbuf.bytes()[..vb.len()].copy_from_slice(vb);
        let mut ibuf = self.buffer(
            ib.len() as u64,
            vk::BufferUsageFlags::INDEX_BUFFER,
            "n1 skin indices",
        )?;
        ibuf.bytes()[..ib.len()].copy_from_slice(ib);
        self.ctr.upload_bytes += (vb.len() + ib.len()) as u64;
        self.ctr.meshes_added += 1;
        let done = self.completed;
        if let Some(k) = self.free_skin.iter().position(|&(s, _)| s <= done) {
            let (_, id) = self.free_skin.swap_remove(k);
            self.skin_meshes[id as usize] = GpuMesh { vbuf, ibuf, pos_at: None };
            return Ok(id);
        }
        self.skin_meshes.push(GpuMesh { vbuf, ibuf, pos_at: None });
        Ok(self.skin_meshes.len() as u32 - 1)
    }

    /// B-287: gives back a skinned mesh (`add_skin_mesh`). Its slot is reused once the GPU is done with it.
    pub fn free_skin_mesh(&mut self, id: u32) {
        let serial = self.last_serial + 1;
        if self.free_skin.iter().any(|x| x.1 == id) {
            return;
        }
        if let Some(gm) = self.skin_meshes.get_mut(id as usize) {
            let old = std::mem::replace(gm, GpuMesh { vbuf: Buf::null(), ibuf: Buf::null(), pos_at: None });
            self.ctr.bytes_freed += old.vbuf.cap + old.ibuf.cap;
            self.ctr.skin_meshes_freed += 1;
            self.defer_at(serial, Garbage::Buffer(old.vbuf));
            self.defer_at(serial, Garbage::Buffer(old.ibuf));
            self.free_skin.push((serial, id));
        }
    }

    /// B-287: gives back a static mesh uploaded by `add_mesh` (the decal path has `free_decal`). The slot draws nothing
    /// until it is reused, once the newest submission that could have drawn it has completed.
    pub fn free_mesh(&mut self, id: u32) {
        let serial = self.last_serial + 1;
        if self.free_meshes.is_free(id) {
            return;
        }
        if let Some(gm) = self.meshes.get_mut(id as usize) {
            let old = std::mem::replace(gm, GpuMesh { vbuf: Buf::null(), ibuf: Buf::null(), pos_at: None });
            self.ctr.bytes_freed += old.vbuf.cap + old.ibuf.cap;
            self.ctr.meshes_freed += 1;
            self.mesh_info[id as usize].sections.clear();
            self.defer_at(serial, Garbage::Buffer(old.vbuf));
            self.defer_at(serial, Garbage::Buffer(old.ibuf));
            // B-316: never offered for reuse, see `MeshSlots`.
            self.free_meshes.release(serial, id, false);
        }
    }

    /// B-287: gives back a texture (`add_texture`) nothing references any more (the caller counts the materials and
    /// light maps that sample it). False, and nothing done, while its upload copy is still queued. The slot is reused by
    /// a later upload once the GPU is done with the image.
    pub fn free_texture(&mut self, id: u32) -> bool {
        let Some(t) = self.textures.get(id as usize) else { return false };
        if id < 3 || t.alloc.is_none() || self.pending.iter().any(|u| u.image == t.image) {
            return false;
        }
        let serial = self.last_serial + 1;
        let old = std::mem::replace(
            &mut self.textures[id as usize],
            Tex { image: vk::Image::null(), view: vk::ImageView::null(), alloc: None, bc5: false, gamma: false, clamp: 0 },
        );
        if let Some(a) = old.alloc {
            self.ctr.bytes_freed += a.size();
            self.defer_at(serial, Garbage::Image(old.image, old.view, a));
        }
        self.ctr.textures_freed += 1;
        self.free_tex.push((serial, id));
        true
    }

    /// (meshes, materials, textures, lights, shaders, pipelines): the ones in use (B-287: slots given back by eviction
    /// or a released variant don't count).
    pub fn counts(&self) -> (usize, usize, usize, usize, usize, usize) {
        (
            self.mesh_info.len() - self.free_meshes.len(),
            self.materials.len() - self.free_mats.len(),
            self.textures.len() - 3 - self.free_tex.len(),
            self.lights.len() - self.free_lights.len(),
            self.store.counts().0,
            self.store.counts().1,
        )
    }

    fn try_add_texture(&mut self, t: &TextureDesc) -> Result<u32> {
        let supported = match t.format {
            TexFormat::Bc1 => self.bc_ok[0],
            TexFormat::Bc2 => self.bc_ok[1],
            TexFormat::Bc3 => self.bc_ok[2],
            TexFormat::Bc5 => self.bc_ok[3],
            _ => true,
        };
        if !supported {
            // No BC on this GPU (most Android GPUs): decode on the CPU to RGBA8 (BC5: RG8), keeping the encoding.
            let srgb = t.srgb && t.format != TexFormat::Bc5;
            let fmt = match (t.format, srgb) {
                (TexFormat::Bc5, _) => vk::Format::R8G8_UNORM,
                (_, true) => vk::Format::R8G8B8A8_SRGB,
                (_, false) => vk::Format::R8G8B8A8_UNORM,
            };
            let decoded: Vec<Vec<u8>> = t
                .mips
                .iter()
                .enumerate()
                .map_while(|(i, m)| {
                    crate::bcdec::decode_mip(t.format, (t.width >> i).max(1), (t.height >> i).max(1), m)
                })
                .collect();
            if decoded.is_empty() {
                self.unsupported_textures += 1;
                return Ok(if t.normal { TEX_NORMAL } else { TEX_GREY });
            }
            self.decoded_textures += 1;
            let mips: Vec<&[u8]> = decoded.iter().map(|v| v.as_slice()).collect();
            let id = self.upload_texture(fmt, t.width, t.height, &mips)?;
            self.textures[id as usize].gamma = t.gamma;
            self.textures[id as usize].clamp = t.clamp;
            return Ok(id);
        }
        let fmt = vk_format(t.format, t.srgb && t.format != TexFormat::Bc5);
        if t.format == TexFormat::R8 {
            let expanded: Vec<Vec<u8>> = t
                .mips
                .iter()
                .map(|m| m.iter().flat_map(|&g| [g, g, g, 255]).collect())
                .collect();
            let mips: Vec<&[u8]> = expanded.iter().map(|v| v.as_slice()).collect();
            let id = self.upload_texture(fmt, t.width, t.height, &mips)?;
            self.textures[id as usize].gamma = t.gamma;
            self.textures[id as usize].clamp = t.clamp;
            return Ok(id);
        }
        let id = self.upload_texture(fmt, t.width, t.height, t.mips)?;
        self.textures[id as usize].gamma = t.gamma;
        self.textures[id as usize].clamp = t.clamp;
        Ok(id)
    }

    fn try_add_mesh(&mut self, m: &MeshDesc) -> Result<u32> {
        // B-316: a static mesh always gets a new slot (see `MeshSlots`); only decal meshes reuse given-back ones.
        self.try_add_mesh_at(m, false)
    }

    fn try_add_mesh_at(&mut self, m: &MeshDesc, reuse: bool) -> Result<u32> {
        let verts: Vec<Vertex> = m
            .positions
            .iter()
            .enumerate()
            .map(|(i, p)| {
                let t = m.tangents.get(i).copied().unwrap_or([1.0, 0.0, 0.0, 1.0]);
                Vertex {
                    pos: *p,
                    nrm: m.normals.get(i).copied().unwrap_or([0.0, 0.0, 1.0]),
                    // The Y/Z swizzle in the model matrix is a reflection: the bitangent sign flips.
                    tan: [t[0], t[1], t[2], -t[3]],
                    uv0: m.uvs.get(i).copied().unwrap_or([0.0, 0.0]),
                    lm_uv: m.lm_uv.get(i).copied().unwrap_or([0.0, 0.0]),
                    col: m.colors.get(i).copied().unwrap_or([255; 4]),
                    uv_sets: {
                        let a = m.uv1.get(i).copied().unwrap_or([0.0, 0.0]);
                        let b = m.uv2.get(i).copied().unwrap_or([0.0, 0.0]);
                        [a[0], a[1], b[0], b[1]]
                    },
                }
            })
            .collect();
        let vb: &[u8] = bytemuck::cast_slice(&verts);
        let ib: &[u8] = bytemuck::cast_slice(m.indices);
        // The positions again, packed, for the god-ray mask's position-only draws (`GpuMesh::pos_at`).
        let pb: &[u8] = if !reuse && god_mask::setting_on() { bytemuck::cast_slice(m.positions) } else { &[] };
        let copy_at = (vb.len() as u64).next_multiple_of(16);
        let pos_at = (!pb.is_empty()).then_some(copy_at);
        let mut vbuf = self.buffer(
            pos_at.map_or(vb.len() as u64, |at| at + pb.len() as u64),
            vk::BufferUsageFlags::VERTEX_BUFFER,
            "n1 vertices",
        )?;
        vbuf.bytes()[..vb.len()].copy_from_slice(vb);
        if let Some(at) = pos_at {
            vbuf.bytes()[at as usize..at as usize + pb.len()].copy_from_slice(pb);
        }
        let mut ibuf = self.buffer(
            ib.len() as u64,
            vk::BufferUsageFlags::INDEX_BUFFER,
            "n1 indices",
        )?;
        ibuf.bytes()[..ib.len()].copy_from_slice(ib);
        self.ctr.upload_bytes += (vb.len() + pb.len() + ib.len()) as u64;
        self.ctr.meshes_added += 1;
        let n = m.indices.len() as u32;
        let info = MeshInfo {
            vertex_count: m.positions.len() as u32,
            sections: m
                .sections
                .iter()
                .filter(|s| s.index_count > 0 && s.first_index + s.index_count <= n)
                .copied()
                .collect(),
            center: m.center,
            radius: m.radius,
            reach_radius: reach_radius(m.center, m.radius, &m.positions),
        };
        // B-228: a decal mesh given back reuses its slot once the GPU is done with it.
        if reuse {
            let done = self.completed;
            if let Some(id) = self.free_meshes.take(done) {
                self.meshes[id as usize] = GpuMesh { vbuf, ibuf, pos_at };
                self.mesh_info[id as usize] = info;
                return Ok(id);
            }
        }
        self.meshes.push(GpuMesh { vbuf, ibuf, pos_at });
        self.mesh_info.push(info);
        Ok(self.mesh_info.len() as u32 - 1)
    }

    /// B-228: a decal's clipped geometry (world space), in a reused slot when one is free.
    pub fn add_decal_mesh(&mut self, m: &MeshDesc) -> Option<u32> {
        match self.try_add_mesh_at(m, true) {
            Ok(id) => Some(id),
            Err(e) => {
                n1log!(log::WARN, "n1ffi: decal mesh upload failed: {e:#}");
                None
            }
        }
    }

    /// B-228: gives back a decal mesh (`add_decal_mesh`) and its own vertex light (`add_decal_light`, or NONE). Their
    /// slots are reused once the newest submission that could have drawn them has completed.
    pub fn free_decal(&mut self, mesh: u32, light: u32) {
        let serial = self.last_serial + 1;
        if let Some(gm) = self.meshes.get_mut(mesh as usize) {
            let old = std::mem::replace(gm, GpuMesh { vbuf: Buf::null(), ibuf: Buf::null(), pos_at: None });
            self.mesh_info[mesh as usize].sections.clear();
            self.defer_at(serial, Garbage::Buffer(old.vbuf));
            self.defer_at(serial, Garbage::Buffer(old.ibuf));
            self.free_meshes.release(serial, mesh, true);
        }
        if let Some(LightInfo::Words { base, count, .. }) = self.lights.get(light as usize) {
            let (base, count) = (*base, *count);
            self.lights[light as usize] = LightInfo::Words { base: 0, count: u32::MAX, sc: [[0.0; 4]; 3] };
            self.free_words.push((serial, base, count));
            self.free_lights.push((serial, light));
        }
    }

    /// B-228: what a receiver's baked light is, for a decal on it: its vertex light words when it is vertex lit with
    /// `vertex_count` vertices (with the per-coefficient scale), else whether it is a lightmap (the decal then uses
    /// the same light id with the receiver's UV1).
    pub fn decal_light_source(&self, light: u32, vertex_count: u32) -> DecalLightSource<'_> {
        match self.lights.get(light as usize) {
            Some(LightInfo::Words { base, count, sc }) if *count == vertex_count => {
                let b = *base as usize * 3;
                match self.light_cpu.get(b..b + *count as usize * 3) {
                    Some(w) => DecalLightSource::Words(w, *sc),
                    None => DecalLightSource::None,
                }
            }
            Some(LightInfo::Map { .. }) => DecalLightSource::Map,
            _ => DecalLightSource::None,
        }
    }

    /// B-228: a vertex light for a decal mesh (three words per vertex), in a reused range when one fits.
    pub fn add_decal_light(&mut self, words: &[u32], sc: [[f32; 4]; 3]) -> u32 {
        let count = (words.len() / 3) as u32;
        let base = self.alloc_words(words);
        self.alloc_light(LightInfo::Words { base, count, sc })
    }

    /// Light words into a freed range when one fits (`free_decal`, `free_light`), else appended.
    fn alloc_words(&mut self, words: &[u32]) -> u32 {
        let count = (words.len() / 3) as u32;
        let done = self.completed;
        match self.free_words.iter().position(|&(s, _, n)| s <= done && n >= count) {
            Some(k) => {
                let (s, base, n) = self.free_words.swap_remove(k);
                if n > count {
                    self.free_words.push((s, base + count, n - count));
                }
                let from = base as usize * 3;
                self.light_cpu[from..from + words.len()].copy_from_slice(words);
                self.light_patches.push((from, from + words.len()));
                base
            }
            None => self.push_words(words),
        }
    }

    /// A light entry in a freed slot when one is free, else a new one.
    fn alloc_light(&mut self, info: LightInfo) -> u32 {
        let done = self.completed;
        if let Some(k) = self.free_lights.iter().position(|&(s, _)| s <= done) {
            let (_, id) = self.free_lights.swap_remove(k);
            self.lights[id as usize] = info;
            return id;
        }
        self.lights.push(info);
        self.lights.len() as u32 - 1
    }

    /// B-287: gives back a component's baked light (`add_component_light`): its vertex-light words, or its light-map
    /// entry (the caller frees the textures). Slot and words are reused once the GPU is done with them.
    pub fn free_light(&mut self, id: u32) {
        if id as usize >= self.lights.len() || self.free_lights.iter().any(|x| x.1 == id) {
            return;
        }
        let serial = self.last_serial + 1;
        let old = std::mem::replace(
            &mut self.lights[id as usize],
            LightInfo::Words { base: 0, count: u32::MAX, sc: [[0.0; 4]; 3] },
        );
        match old {
            LightInfo::Words { base, count, .. } if count != u32::MAX => {
                self.ctr.bytes_freed += count as u64 * 12;
                self.free_words.push((serial, base, count));
            }
            LightInfo::Map { set, .. } => self.free_lm.push((serial, set)),
            _ => {}
        }
        if let Some(cached) = self.cached_shadows.remove(&id) {
            if let Some(set) = cached.set {
                self.free_lm.push((serial, set));
            }
            self.ctr.bytes_freed += cached.count as u64 * 12;
            self.free_words.push((serial, cached.base, cached.count));
        }
        self.ctr.lights_freed += 1;
        self.free_lights.push((serial, id));
    }

    /// A flat grey material for primitives whose own material isn't known (yet).
    pub fn grey_material(&mut self) -> u32 {
        if self.grey_mat == NONE {
            self.grey_mat = self.add_material(&MaterialDesc {
                texture: NONE,
                blend: Blend::Opaque,
                two_sided: false,
                casts_god_rays: false,
                def: None,
                textures: &[],
                unpack: &[],
            });
        }
        self.grey_mat
    }

    fn push_words(&mut self, words: &[u32]) -> u32 {
        let base = (self.light_cpu.len() / 3) as u32;
        self.light_cpu.extend_from_slice(words);
        base
    }
}

/// What `sync_light` does with the vertex-light buffer (B-264): the new capacity if the words (`len_words` of them, 4 bytes
/// each) no longer fit `cap` bytes, the words the GPU copies from the old buffer, and where the CPU copy starts.
#[derive(Debug, PartialEq, Eq)]
struct LightSyncPlan {
    grow_to: Option<u64>,
    gpu_copy_words: usize,
    cpu_from: usize,
}

fn light_sync_plan(len_words: usize, dirty_from: usize, cap: u64, fast: bool) -> LightSyncPlan {
    let need = len_words as u64 * 4;
    if need <= cap {
        return LightSyncPlan { grow_to: None, gpu_copy_words: 0, cpu_from: dirty_from };
    }
    let mut new_cap = cap.max(1 << 20);
    while new_cap < need {
        new_cap *= 2;
    }
    // The old buffer holds `dirty_from` current words (the rest were never written to it).
    let keep = if fast { dirty_from.min(len_words) } else { 0 };
    LightSyncPlan { grow_to: Some(new_cap), gpu_copy_words: keep, cpu_from: keep }
}

/// Legacy single-colour vertex light as three identical words (bytes A, R, G, B; the shader reads `.yzw`), scale 4.
fn legacy_word(c: [f32; 3]) -> u32 {
    let q = |v: f32| ((v / 4.0).clamp(0.0, 1.0) * 255.0 + 0.5) as u32;
    255 | q(c[0]) << 8 | q(c[1]) << 16 | q(c[2]) << 24
}

fn sc4(s: [[f32; 3]; 3]) -> [[f32; 4]; 3] {
    s.map(|c| [c[0], c[1], c[2], 0.0])
}

impl Backend for Renderer {
    fn add_texture(&mut self, t: &TextureDesc) -> u32 {
        self.try_add_texture(t).unwrap_or_else(|e| {
            n1log!(log::WARN, "n1ffi: texture upload failed: {e:#}");
            TEX_GREY
        })
    }
    fn add_material(&mut self, m: &MaterialDesc) -> u32 {
        match self.try_add_material(m) {
            Ok(id) => id,
            Err(e) => {
                n1log!(log::WARN, "n1ffi: material failed: {e:#}");
                NONE
            }
        }
    }
    fn free_mesh(&mut self, id: u32) {
        Renderer::free_mesh(self, id)
    }
    fn free_texture(&mut self, id: u32) -> bool {
        Renderer::free_texture(self, id)
    }
    fn free_light(&mut self, id: u32) {
        Renderer::free_light(self, id)
    }
    fn remove_material(&mut self, id: u32) {
        // Reused once the newest submission that could have drawn it has completed (the resolver only releases
        // materials no instance named for many frames, so that is long past by then).
        if (id as usize) < self.materials.len() && id != self.grey_mat && !self.free_mats.iter().any(|x| x.1 == id) {
            self.ctr.materials_freed += 1;
            self.free_mats.push((self.last_serial + 1, id));
        }
    }
    fn add_mesh(&mut self, m: &MeshDesc) -> u32 {
        // A failed upload must still return an id the draw list can index: add an empty mesh then.
        match self.try_add_mesh(m) {
            Ok(id) => id,
            Err(e) => {
                n1log!(log::WARN, "n1ffi: mesh upload failed: {e:#}");
                let empty = MeshDesc {
                    positions: &[[0.0; 3]],
                    uvs: &[],
                    uv1: &[],
                    uv2: &[],
                    lm_uv: &[],
                    normals: &[],
                    tangents: &[],
                    colors: &[],
                    indices: &[0, 0, 0],
                    sections: &[],
                    center: [0.0; 3],
                    radius: 0.0,
                };
                self.try_add_mesh(&empty).expect("empty mesh")
            }
        }
    }
    fn add_light(&mut self, colors: &[[f32; 3]]) -> u32 {
        let words: Vec<u32> = colors
            .iter()
            .flat_map(|c| {
                let w = legacy_word(*c);
                [w, w, w]
            })
            .collect();
        let base = self.alloc_words(&words);
        self.alloc_light(LightInfo::Words {
            base,
            count: colors.len() as u32,
            sc: [[4.0, 4.0, 4.0, 0.0]; 3],
        })
    }
    fn add_component_light(
        &mut self,
        light: Option<&ComponentLight>,
        lightmaps: [u32; 3],
        shadows: &[(&assetdb::ShadowMap, u32)],
    ) -> u32 {
        use assetdb::ShadowSamples;
        let mut masks = [TEX_BLACK; CACHED_SHADOWS];
        let mut selected = Vec::new();
        // One row per mask. Texture rows have the atlas transform, vertex rows point
        // past the rows into the visibility samples in this allocation.
        let mut words = if shadows.is_empty() { vec![] } else { vec![0; CACHED_SHADOWS * SHADOW_WORDS] };
        for &(map, texture) in shadows {
            if map.guid == [0; 4] || selected.iter().any(|(guid, _)| *guid == map.guid) {
                continue;
            }
            let i = selected.len();
            if i == CACHED_SHADOWS {
                n1log!(log::WARN, "n1ffi: too many cached shadow maps on one component");
                break;
            }
            let v = match &map.samples {
                ShadowSamples::Texture { scale, bias, .. } if texture != NONE => {
                    masks[i] = texture;
                    words[i * SHADOW_WORDS] = NONE;
                    for (j, x) in scale.iter().chain(bias).enumerate() {
                        words[i * SHADOW_WORDS + j + 1] = x.to_bits();
                    }
                    None
                }
                ShadowSamples::Vertex(v) if !v.is_empty() => {
                    words[i * SHADOW_WORDS] = words.len() as u32;
                    words.extend(v.iter().map(|x| x.to_bits()));
                    Some(v.len())
                }
                _ => continue,
            };
            selected.push((map.guid, v));
        }
        let light_id = match light {
            Some(ComponentLight::Unbaked) if self.knobs.unbaked => self.alloc_light(LightInfo::Unbaked),
            Some(ComponentLight::Legacy(c)) => self.add_light(c),
            Some(ComponentLight::Dir { words, scale }) => {
                let base = self.alloc_words(&words[..words.len() / 3 * 3]);
                self.alloc_light(LightInfo::Words {
                    base,
                    count: (words.len() / 3) as u32,
                    sc: sc4(*scale),
                })
            }
            Some(ComponentLight::Map { scale, coord_scale, coord_bias, .. }) if lightmaps[0] != NONE => {
                match self.lm_set(lightmaps, masks) {
                    Ok(set) => self.alloc_light(LightInfo::Map {
                        set,
                        sc: sc4(*scale),
                        xf: [coord_scale[0], coord_scale[1], coord_bias[0], coord_bias[1]],
                    }),
                    Err(e) => {
                        n1log!(log::WARN, "n1ffi: lightmap set failed: {e:#}");
                        NONE
                    }
                }
            }
            _ => NONE,
        };
        if selected.is_empty() {
            return light_id;
        }
        let set = if masks.iter().any(|&t| t != TEX_BLACK) && !matches!(self.lights.get(light_id as usize), Some(LightInfo::Map { .. })) {
            match self.lm_set([TEX_BLACK; 3], masks) {
                Ok(set) => Some(set),
                Err(e) => {
                    n1log!(log::WARN, "n1ffi: cached shadow set failed: {e:#}");
                    return light_id;
                }
            }
        } else {
            None
        };
        words.resize(words.len().div_ceil(3) * 3, 0);
        let base = self.alloc_words(&words);
        let id = if light_id == NONE { self.alloc_light(LightInfo::NoBake) } else { light_id };
        self.cached_shadows.insert(id, CachedShadows {
            set, base, count: (words.len() / 3) as u32, maps: selected,
        });
        id
    }
}

impl Drop for Renderer {
    /// The host must have waited for the GPU to finish with everything recorded.
    fn drop(&mut self) {
        unsafe {
            let deferred = std::mem::take(&mut self.deferred);
            for (_, g) in deferred {
                self.free(g);
            }
            for u in std::mem::take(&mut self.pending) {
                self.free(Garbage::Buffer(u.staging));
            }
            if let Some(g) = self.gprof.take() {
                g.destroy(&self.device);
            }
            self.ab_free();
            if let Some(rt) = self.motion.destroy(&self.device) {
                self.free(Garbage::Image(rt.image, rt.view, rt.alloc));
            }
            for s in std::mem::take(&mut self.slots) {
                self.free(Garbage::Buffer(s.buf));
                self.free(Garbage::Buffer(s.pbuf));
            }
            self.pg_drop_buffers();
            self.tg_drop_buffers();
            let light = std::mem::replace(&mut self.light, Buf::null());
            self.free(Garbage::Buffer(light));
            for m in std::mem::take(&mut self.meshes)
                .into_iter()
                .chain(std::mem::take(&mut self.skin_meshes))
            {
                self.free(Garbage::Buffer(m.vbuf));
                self.free(Garbage::Buffer(m.ibuf));
            }
            for m in std::mem::take(&mut self.materials) {
                self.free(Garbage::Buffer(m._params));
            }
            for mut t in std::mem::take(&mut self.textures) {
                if let Some(a) = t.alloc.take() {
                    self.free(Garbage::Image(t.image, t.view, a));
                }
            }
            let mut rts: Vec<Rt> = [self.hdr.take(), self.depth.take(), self.graded.take(), self.destc.take(), self.distortion.take(), self.outline_mask.take(), self.god.take(), self.god_mask.take(), self.god_depth.take()].into_iter().flatten().collect();
            if let Some(b) = self.bloom.take() {
                rts.extend(b);
            }
            if let Some(r) = self.ao_targets.take() { rts.extend(r); }
            rts.extend(self.msaa.take().into_iter().flatten());
            for r in rts {
                self.free(Garbage::Image(r.image, r.view, r.alloc));
            }
            if let Some(mut a) = self.aa.take() {
                for r in a.take_targets() {
                    self.free(Garbage::Image(r.image, r.view, r.alloc));
                }
                a.destroy(&self.device);
            }
            // Workers first: a startup step still running then gives up instead of saving half a manifest (B-223).
            self.store.shutdown();
            crate::precompile::flush(&self.store);
            self.pg.destroy(&self.device);
            self.tg.destroy(&self.device);
            let pipes: Vec<vk::Pipeline> = self.post_pipes.drain().map(|x| x.1).collect();
            for p in pipes {
                self.device.destroy_pipeline(p, None);
            }
            for p in self.pools.drain(..) {
                self.device.destroy_descriptor_pool(p, None);
            }
            self.store.destroy();
            for (_, s) in self.material_samplers {
                self.device.destroy_sampler(s, None);
            }
            for s in [self.lm_sampler, self.post_sampler] {
                self.device.destroy_sampler(s, None);
            }
            self.device.destroy_pipeline_layout(self.post_pipe_layout, None);
            for l in [self.set0_layout, self.lm_layout, self.post_layout] {
                self.device.destroy_descriptor_set_layout(l, None);
            }
            self.device.destroy_shader_module(self.post_module, None);
            if let Some((m, _)) = self.post_leg.take() {
                self.device.destroy_shader_module(m, None);
            }
            for (_, m) in self.post_split.drain().chain(self.post_split_leg.drain()) {
                self.device.destroy_shader_module(m, None);
            }
            self.shadows.destroy(&self.device, self.allocator.as_mut().unwrap());
            self.god_coverage.destroy(&self.device);
            if let Some(mut o) = self.outline.take() {
                o.destroy(&self.device);
            }
            self.allocator.take();
        }
    }
}

/// Mesh slots given back (static meshes by B-287 eviction, decal meshes by `free_decal`). A slot is empty (draws
/// nothing) from `release` on. Only a decal slot may be handed out again (`take`), and only once the serial of its last
/// possible use has completed.
///
/// B-316: a static mesh uploaded into a slot a static mesh of an earlier chapter had used drew about 11% darker than
/// the same mesh in a fresh process (lit surfaces of a level after other chapters had been played), so evicted static
/// slots stay empty and the next static mesh appends. The empty slot costs a few bytes of `MeshInfo`; its GPU buffers
/// are freed all the same.
#[derive(Default)]
struct MeshSlots {
    /// (serial of the slot's last possible use, id, may be reused)
    free: Vec<(u64, u32, bool)>,
}

impl MeshSlots {
    fn release(&mut self, serial: u64, id: u32, reusable: bool) {
        self.free.push((serial, id, reusable));
    }

    fn is_free(&self, id: u32) -> bool {
        self.free.iter().any(|f| f.1 == id)
    }

    /// A reusable slot whose last use has completed (`done` is the newest completed serial).
    fn take(&mut self, done: u64) -> Option<u32> {
        let k = self.free.iter().position(|&(s, _, r)| r && s <= done)?;
        Some(self.free.swap_remove(k).1)
    }

    /// Slots currently given back, reusable or not.
    fn len(&self) -> usize {
        self.free.len()
    }
}

#[cfg(test)]
mod reach_tests {
    use super::{light_reaches, reach_radius};

    fn light(pos: [f32; 3], radius: f32) -> [f32; lightfeed::pack::LIGHT_F32] {
        let mut l = [0.0; lightfeed::pack::LIGHT_F32];
        l[..3].copy_from_slice(&pos);
        l[3] = 1.0 / radius;
        l
    }

    /// A rejected light is farther than its radius from every point of the sphere, so the shader's x = d^2 / radius^2 is
    /// at least 1 there and its point, spot and specular terms are exactly zero.
    #[test]
    fn rejects_only_lights_that_cannot_touch_the_sphere() {
        let l = light([0.0, 0.0, 0.0], 100.0);
        assert!(light_reaches(&l, [150.0, 0.0, 0.0], 60.0), "overlaps");
        assert!(light_reaches(&l, [159.0, 0.0, 0.0], 60.0), "just touches");
        assert!(light_reaches(&l, [160.5, 0.0, 0.0], 60.0), "inside the margin");
        assert!(!light_reaches(&l, [400.0, 0.0, 0.0], 60.0), "far away");
        for k in 0..1000 {
            let c = [170.0 + k as f32, 3.0, -2.0];
            if light_reaches(&l, c, 60.0) {
                continue;
            }
            // The sphere's nearest point to the light, and the shader's x there.
            let d = (c[0] * c[0] + c[1] * c[1] + c[2] * c[2]).sqrt();
            let p = c.map(|x| x * (d - 60.0) / d);
            let x = (p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) * l[3] * l[3];
            assert!(x >= 1.0, "rejected at x {x}");
        }
        assert!(light_reaches(&light([0.0; 3], f32::INFINITY), [1e6, 0.0, 0.0], 1.0), "no radius: always reaches");
    }

    #[test]
    fn reach_radius_holds_every_vertex() {
        let pts = [[0.0, 0.0, 0.0], [3.0, 4.0, 0.0], [-1.0, 0.0, 0.0]];
        assert!(reach_radius([0.0; 3], 2.0, &pts) >= 5.0, "a vertex beyond the cooked radius");
        assert!(reach_radius([0.0; 3], 9.0, &pts) >= 9.0, "never below the cooked radius");
    }
}

#[cfg(test)]
mod mesh_slot_tests {
    use super::MeshSlots;

    #[test]
    fn static_slots_are_never_handed_out_again() {
        let mut m = MeshSlots::default();
        m.release(5, 7, false);
        assert_eq!(m.take(u64::MAX), None);
        assert!(m.is_free(7));
        assert_eq!(m.len(), 1);
    }

    #[test]
    fn decal_slot_waits_for_the_gpu() {
        let mut m = MeshSlots::default();
        m.release(5, 3, true);
        assert_eq!(m.take(4), None);
        assert_eq!(m.take(5), Some(3));
        assert_eq!(m.take(5), None);
        assert!(!m.is_free(3));
    }

    #[test]
    fn decal_reuse_skips_static_slots() {
        let mut m = MeshSlots::default();
        m.release(1, 10, false);
        m.release(1, 11, true);
        assert_eq!(m.take(9), Some(11));
        assert_eq!(m.take(9), None);
        assert_eq!(m.len(), 1);
    }
}

#[cfg(test)]
mod light_sync_tests {
    use super::*;

    #[test]
    fn fits_means_no_growth() {
        let p = light_sync_plan(1000, 400, 4000, true);
        assert_eq!(p, LightSyncPlan { grow_to: None, gpu_copy_words: 0, cpu_from: 400 });
    }

    #[test]
    fn growth_copies_the_synced_words_on_the_gpu() {
        // 27 MB of words in a 16 MB buffer, 20 MB synced before: 32 MB buffer, 20 MB by GPU copy, the CPU writes the rest.
        let (len, synced) = (27 << 18, 20 << 18);
        let p = light_sync_plan(len, synced, 16 << 20, true);
        assert_eq!(p, LightSyncPlan { grow_to: Some(32 << 20), gpu_copy_words: synced, cpu_from: synced });
    }

    #[test]
    fn growth_doubles_until_it_fits() {
        let p = light_sync_plan(100 << 18, 1 << 18, 4 << 20, true);
        assert_eq!(p.grow_to, Some(128 << 20)); // 100 MB of words -> 128 MB
        assert_eq!(p.gpu_copy_words, 1 << 18);
    }

    #[test]
    fn switch_off_rewrites_everything_from_the_cpu() {
        let p = light_sync_plan(27 << 18, 20 << 18, 16 << 20, false);
        assert_eq!(p, LightSyncPlan { grow_to: Some(32 << 20), gpu_copy_words: 0, cpu_from: 0 });
    }

    #[test]
    fn nothing_synced_yet_copies_nothing() {
        let p = light_sync_plan(5 << 18, 0, 4 << 20, true);
        assert_eq!(p, LightSyncPlan { grow_to: Some(8 << 20), gpu_copy_words: 0, cpu_from: 0 });
    }
}

#[cfg(test)]
mod aniso_tests {
    use super::{GAME_MAX_ANISO, aniso_level};

    #[test]
    fn defaults_to_the_games_own_level() {
        assert_eq!(GAME_MAX_ANISO, 4.0);
        assert_eq!(aniso_level(None, true, 16.0), 4.0);
        assert_eq!(aniso_level(Some("junk"), true, 16.0), 4.0);
        assert_eq!(aniso_level(Some(""), true, 16.0), 4.0);
    }

    #[test]
    fn override_sets_the_cap_up_to_16() {
        assert_eq!(aniso_level(Some("2"), true, 16.0), 2.0);
        assert_eq!(aniso_level(Some(" 8 "), true, 16.0), 8.0);
        assert_eq!(aniso_level(Some("16"), true, 16.0), 16.0);
        assert_eq!(aniso_level(Some("64"), true, 16.0), 16.0);
    }

    #[test]
    fn zero_and_one_turn_it_off() {
        assert_eq!(aniso_level(Some("0"), true, 16.0), 0.0);
        assert_eq!(aniso_level(Some("1"), true, 16.0), 0.0);
        assert_eq!(aniso_level(Some("-3"), true, 16.0), 0.0);
    }

    #[test]
    fn never_above_what_the_device_offers() {
        assert_eq!(aniso_level(None, true, 2.0), 2.0);
        assert_eq!(aniso_level(Some("16"), true, 8.0), 8.0);
        assert_eq!(aniso_level(None, false, 16.0), 0.0);
        assert_eq!(aniso_level(Some("16"), false, 16.0), 0.0);
    }
}

/// The sniper scope's vertical shape factor for a frame `w` x `h`: the scope's mapping is made for 16:9, so a taller
/// frame (16:10) stretches the lens by (16/9) / (w/h); this factor undoes it. 1 for 16:9 and wider frames.
pub fn scope_shape_factor(w: u32, h: u32) -> f32 {
    let a = w as f32 / h.max(1) as f32;
    let nine = 16.0 / 9.0;
    if a < nine * 0.99 { nine / a } else { 1.0 }
}

#[cfg(test)]
mod scope_shape_tests {
    use super::scope_shape_factor;

    #[test]
    fn scope_shape() {
        assert_eq!(scope_shape_factor(1280, 720), 1.0);
        assert_eq!(scope_shape_factor(1920, 1080), 1.0);
        assert_eq!(scope_shape_factor(1280, 548), 1.0); // 21:9
        assert!((scope_shape_factor(1280, 800) - 800.0 / 720.0).abs() < 1e-5);
        assert!((scope_shape_factor(1920, 1200) - 800.0 / 720.0).abs() < 1e-5);
        assert!((scope_shape_factor(2880, 1800) - 800.0 / 720.0).abs() < 1e-5);
    }
}

#[cfg(test)]
mod split_entries_tests {
    use super::*;

    #[test]
    fn split_entries_only_on_adreno_and_old_amd_drivers() {
        use vk::DriverId as D;
        // Adreno: always (B-332), whatever else is true.
        assert!(split_entries_default(0x5143, None, true));
        assert!(split_entries_default(0x5143, None, false));
        // AMD's own drivers without dynamic rendering (GitHub #64): split.
        assert!(split_entries_default(0x1002, Some(D::AMD_PROPRIETARY), false));
        assert!(split_entries_default(0x1002, Some(D::AMD_OPEN_SOURCE), false));
        // AMD's own drivers with dynamic rendering (newer drivers and cards): unchanged.
        assert!(!split_entries_default(0x1002, Some(D::AMD_PROPRIETARY), true));
        assert!(!split_entries_default(0x1002, Some(D::AMD_OPEN_SOURCE), true));
        // AMD cards on Mesa (RADV, the Steam Deck), or an AMD driver too old to report its ID: unchanged.
        assert!(!split_entries_default(0x1002, Some(D::MESA_RADV), false));
        assert!(!split_entries_default(0x1002, None, false));
        // NVIDIA, Intel, Apple and others: unchanged, with or without dynamic rendering.
        for vendor in [0x10de, 0x8086, 0x106b, 0x13b5] {
            assert!(!split_entries_default(vendor, None, false));
            assert!(!split_entries_default(vendor, None, true));
        }
    }

    #[test]
    fn decision_reports_the_automatic_choice_whatever_was_forced() {
        use shaders::SplitSource::{Auto, Env, Setting};
        use vk::DriverId as D;
        let old_amd = Some(D::AMD_PROPRIETARY);
        let d = split_entries_decision(0x1002, old_amd, false, None, None);
        assert_eq!((d.on, d.source, d.auto_on, d.auto_reason), (true, Auto, true, "AMD driver without dynamic rendering"));
        let d = split_entries_decision(0x5143, None, true, None, None);
        assert_eq!((d.on, d.source, d.auto_on, d.auto_reason), (true, Auto, true, "Qualcomm Adreno"));
        let d = split_entries_decision(0x10de, None, true, None, None);
        assert_eq!((d.on, d.source, d.auto_on, d.auto_reason), (false, Auto, false, "not needed on this GPU"));
        // Forced off on an old AMD driver: off, but the automatic answer stays "on" so the launcher's label is true.
        let d = split_entries_decision(0x1002, old_amd, false, Some("0"), Some("setting"));
        assert_eq!((d.on, d.source, d.auto_on), (false, Setting, true));
        // Forced on elsewhere; the player's own environment variable.
        let d = split_entries_decision(0x10de, None, true, Some("1"), None);
        assert_eq!((d.on, d.source, d.auto_on), (true, Env, false));
        let d = split_entries_decision(0x10de, None, true, Some("1"), Some("other"));
        assert_eq!(d.source, Env);
        // Anything but 1 or 0 is automatic, and a stray "from" without a value changes nothing.
        let d = split_entries_decision(0x10de, None, true, Some("yes"), Some("setting"));
        assert_eq!((d.on, d.source), (false, Auto));
    }
}

