//! Shader assembly: splices a compiled material into the scene shader.
use crate::codegen::Compiled;

pub const SCENE_WGSL: &str = include_str!("scene.wgsl");
pub const GLOBALS_WGSL: &str = include_str!("globals.wgsl");
pub const FOG_WGSL: &str = include_str!("fog.wgsl");
pub const ENVLIGHT_WGSL: &str = include_str!("envlight.wgsl");
pub const POST_WGSL: &str = include_str!("post.wgsl");
/// B-189: the scene shader's shadow hook. The ash renderer (n1ffi) replaces this stub with real modulated shadows.
pub const SHADOW_STUB: &str = "fn shadow_mod(ii: u32, wpos: vec3<f32>, n: vec3<f32>, fp: vec2<f32>) -> vec3<f32> { return vec3<f32>(1.0); }\n";

const DISTORTION: &str = r#"
@fragment
fn fs_distortion(i: VOut, @builtin(front_facing) ff: bool) -> @location(0) vec4<f32> {
    let N = select(-normalize(i.nrm), normalize(i.nrm), ff);
    let T = normalize(i.tan.xyz - N * dot(N, i.tan.xyz));
    let B = cross(N, T) * i.tan.w;
    let V = normalize(g.cam_pos.xyz - i.wpos);
    let m = eval_material(material_input(i, N, T, B, V));
    if (MASKED && m.mask < CLIP) { discard; }
    let offset = m.distortion * (4.0 / 255.0);
    return vec4<f32>(max(offset, vec2<f32>(0.0)), max(-offset, vec2<f32>(0.0)));
}

"#;

const GOD_MASK: &str = r#"
fn god_mask_alpha(i: VOut, ff: bool) -> f32 {
    let N = select(-normalize(i.nrm), normalize(i.nrm), ff);
    let T = normalize(i.tan.xyz - N * dot(N, i.tan.xyz));
    let B = cross(N, T) * i.tan.w;
    let V = normalize(g.cam_pos.xyz - i.wpos);
    return eval_material(material_input(i, N, T, B, V)).mask;
}

@fragment
fn fs_god_block(i: VOut, @builtin(front_facing) ff: bool) -> @location(0) f32 {
    if (god_mask_alpha(i, ff) < CLIP) { discard; }
    return 0.0;
}

@fragment
fn fs_god_sky(i: VOut, @builtin(front_facing) ff: bool) -> @location(0) f32 {
    if (god_mask_alpha(i, ff) < CLIP) { discard; }
    return 1.0;
}

"#;

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub struct ShaderFlags {
    pub masked: bool,
    pub unlit: bool,
    pub translucent: bool,
    pub clip: u32, // clip value * 1000
    /// Feature toggles compiled into the shader (for per-step cost measurement and cheap targets).
    pub lm: bool,
    pub nmap: bool,
    pub spec: bool,
    pub fog: bool,
    /// N10: dynamic lights and light environments.
    pub dynl: bool,
    /// B-235: the lightmaps are uploaded raw (UNORM) and take Xenos's piecewise-linear gamma curve in the shader.
    pub lm_pwl: bool,
    /// What distance fog fades the surface toward: 0 the fog colour (opaque and alpha-blended draws), 1 black
    /// (additive: fog only dims what is added), 2 white (modulate: fog fades the darkening out). B-273.
    pub fog_mode: u8,
}

impl ShaderFlags {
    pub fn new(masked: bool, unlit: bool, translucent: bool, clip: u32) -> Self {
        ShaderFlags { masked, unlit, translucent, clip, lm: true, nmap: true, spec: true, fog: true, dynl: true, lm_pwl: false, fog_mode: 0 }
    }
}

pub fn assemble(c: &Compiled, f: ShaderFlags, sample_shading: bool) -> String {
    assemble_with(c, f, sample_shading, vertex_specular_on())
}

/// [`assemble`] with the vertex specular chosen by the caller (the tests build both).
pub fn assemble_with(c: &Compiled, f: ShaderFlags, sample_shading: bool, vertex_specular: bool) -> String {
    let mut textures = String::new();
    let mut body = String::new();
    for l in c.body.lines() {
        if l.starts_with("@group(1) @binding(") {
            textures.push_str(l);
            textures.push('\n');
        } else {
            body.push_str(l);
            body.push('\n');
        }
    }
    // B-327: the scene depth is bound (set 0, binding 10) only for shaders that read it.
    let soft = body.contains("fi.scene_w");
    let scene_depth = if soft {
        "@group(0) @binding(10) var scene_depth: texture_depth_2d;\n\
         fn scene_view_w(frag: vec2<f32>) -> f32 {\n\
         \x20   let d = textureLoad(scene_depth, vec2<i32>(frag), 0);\n\
         \x20   return select(1.0e9, g.vol_n.y / d, d > 0.0);\n\
         }\n"
    } else {
        ""
    };
    SCENE_WGSL
        .replace("VTX_SPEC_HL", if vertex_specular { "true" } else { "false" })
        .replace("{{SCENE_INTERPOLATION}}", if sample_shading { "@interpolate(perspective, sample) " } else { "" })
        .replace("{{GLOBALS}}", GLOBALS_WGSL)
        .replace("{{FOG}}", FOG_WGSL)
        .replace("{{SCENE_DEPTH}}", scene_depth)
        .replace("SCENE_W_EXPR", if soft { "select(1.0e9, scene_view_w(i.pos.xy), g.vol_n.z > 0.5)" } else { "1.0e9" })
        .replace("{{MP_N}}", &c.params.len().max(1).to_string())
        .replace("{{TEXTURES}}", &textures)
        .replace("{{DEST_COLOR_TEXTURE}}", if c.dest { "\n@group(0) @binding(12) var dest_color: texture_2d<f32>;\n" } else { "" })
        .replace("{{DEST_COLOR_FIELD}}", if c.dest { "    dest_color: vec4<f32>,\n" } else { "" })
        .replace("{{MATERIAL_INPUT}}", if c.dest {
            "var fi = material_input(i, N, T0, B, V);\n    fi.dest_color = textureLoad(dest_color, vec2<i32>(i.pos.xy), 0);"
        } else {
            "let fi = material_input(i, N, T0, B, V);"
        })
        .replace("{{ENVLIGHT}}", ENVLIGHT_WGSL)
        .replace("{{SHADOW}}", SHADOW_STUB)
        .replace("SHADOW_RX", if f.translucent { "false" } else { "true" })
        .replace("{{BODY}}", &body)
        .replace("VIEW_TS_ON", if body.contains("fi.view_ts") || (vertex_specular && f.lm && f.spec) { "true" } else { "false" })
        .replace("UV_SETS_ON", if body.contains("fi.uv1") || body.contains("fi.uv2") { "true" } else { "false" })
        .replace("{{DISTORTION_FIELD}}", if c.distortion { "    distortion: vec2<f32>,\n" } else { "" })
        .replace("{{DISTORTION}}", if c.distortion { DISTORTION } else { "" })
        .replace("{{GOD_MASK}}", if f.masked { GOD_MASK } else { "" })
        .replace("LM_PWL", if f.lm_pwl { "true" } else { "false" })
        .replace("LM_ON", if f.lm { "true" } else { "false" })
        .replace("NMAP_ON", if f.nmap { "true" } else { "false" })
        .replace("SPEC_ON", if f.spec { "true" } else { "false" })
        .replace("DYN_ON", if f.dynl { "true" } else { "false" })
        .replace("USES_LIGHTVEC", if body.contains("fi.light_ts") { "true" } else { "false" })
        .replace("FOG_MODE", match f.fog_mode { 1 => "1u", 2 => "2u", _ => "0u" })
        .replace("FOG_ON", if f.fog { "true" } else { "false" })
        .replace("MASKED", if f.masked { "true" } else { "false" })
        .replace("UNLIT", if f.unlit { "true" } else { "false" })
        .replace("CLIP", &format!("{:?}", f.clip as f32 / 1000.0))
        .replace("OPACITY_EXPR", if f.translucent { "clamp(m.opacity, 0.0, 1.0)" } else { "1.0" })
}

/// The launcher's "Vertex lighting highlights" setting (`n1_set_vertex_specular`, called once before the renderer starts).
static VERTEX_SPECULAR_SETTING: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(true);

pub fn set_vertex_specular_setting(on: bool) {
    VERTEX_SPECULAR_SETTING.store(on, std::sync::atomic::Ordering::Relaxed);
}

/// Boma's baked vertex specular (the reflection weights of the vertex lightmap, in the base pass) is drawn: the setting
/// is on and `BOTS_N1_VERTEX_SPECULAR` is not 0. Off gives the picture and the cost of the shader without that term:
/// the sun lobe as before, no tangent-space camera vector for lightmapped statics that don't read it. It is a constant in
/// the shader text, so every shader (and the warm-start key, which hashes the text) follows it.
pub fn vertex_specular_on() -> bool {
    static ENV: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    VERTEX_SPECULAR_SETTING.load(std::sync::atomic::Ordering::Relaxed)
        && *ENV.get_or_init(|| std::env::var("BOTS_N1_VERTEX_SPECULAR").map_or(true, |v| v != "0"))
}
