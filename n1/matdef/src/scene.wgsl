// Scene shader: vertex stage, fragment lighting, and (spliced in) the per-material `eval_material`.
// Plain WGSL, no wgpu-only features: naga compiles it to SPIR-V for the ash path.

{{GLOBALS}}

struct Instance {
    model: mat4x4<f32>,
    light_base: i32,
    flags: u32,           // 0 none (dynamic), 1 directional vertex light, 2 texture lightmap
    p1: u32,
    p2: u32,
    // sc0.w records whether the fallback sun can light this mesh.
    // 0 uses regular lighting.
    // Unbaked meshes use 1 when the channels and light volumes admit the sun, even if it doesn't reach
    // dynamic objects in general, or 2 to drop its diff & spec light.
    sc0: vec4<f32>,       // RGB scale per light coefficient (vertex light or lightmap), or upper sky for an unbaked mesh
    // sc1.w is 1 when sc0.rgb and sc1.rgb carry the upper and lower skies from the mesh's guest scene attachment.
    sc1: vec4<f32>,
    sc2: vec4<f32>,
    lm_xf: vec4<f32>,     // lightmap uv scale and bias
    cached_shadow: vec4<u32>, // metadata word offset, mask count (bits 0-7) and reach bits (8-15), two words of packed light indices
};

@group(0) @binding(1) var<storage, read> instances: array<Instance>;
@group(0) @binding(2) var<storage, read> light: array<u32>;
// N10: dynamic lights. See lightfeed/src/pack.rs for the layouts.
@group(0) @binding(3) var<storage, read> dyn_lights: array<vec4<f32>>;     // 4 vec4 per light
@group(0) @binding(4) var<storage, read> inst_dyn: array<vec2<u32>>;       // per instance: 4x8-bit light ids, env + 1
@group(0) @binding(5) var<storage, read> envs: array<vec4<f32>>;           // 13 vec4 per light environment

struct MatParams { c: array<vec4<f32>, {{MP_N}}> };
@group(1) @binding(0) var smp: sampler;
@group(1) @binding(1) var<uniform> mp: MatParams;
{{TEXTURES}}{{DEST_COLOR_TEXTURE}}

@group(2) @binding(0) var lm0: texture_2d<f32>;
@group(2) @binding(1) var lm1: texture_2d<f32>;
@group(2) @binding(2) var lm2: texture_2d<f32>;
@group(2) @binding(3) var lms: sampler;
@group(2) @binding(4) var mask0: texture_2d<f32>;
@group(2) @binding(5) var mask1: texture_2d<f32>;
@group(2) @binding(6) var mask2: texture_2d<f32>;
@group(2) @binding(7) var mask3: texture_2d<f32>;
@group(2) @binding(8) var mask4: texture_2d<f32>;

{{SCENE_DEPTH}}

{{FOG}}

struct VOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) {{SCENE_INTERPOLATION}}wpos: vec3<f32>,
    @location(1) {{SCENE_INTERPOLATION}}nrm: vec3<f32>,
    @location(2) {{SCENE_INTERPOLATION}}tan: vec4<f32>,
    @location(3) {{SCENE_INTERPOLATION}}uv: vec4<f32>,
    @location(4) {{SCENE_INTERPOLATION}}vcol: vec4<f32>,
    @location(5) {{SCENE_INTERPOLATION}}l0: vec3<f32>,
    @location(6) {{SCENE_INTERPOLATION}}l1: vec3<f32>,
    @location(7) {{SCENE_INTERPOLATION}}l2: vec3<f32>,
    @location(8) @interpolate(flat) inst: u32,
    @location(9) {{SCENE_INTERPOLATION}}uv2_lm: vec4<f32>,
    @location(10) {{SCENE_INTERPOLATION}}shadow_uv01: vec4<f32>, // raw lightmap UV, then visibility for maps 0 and 1
    @location(11) {{SCENE_INTERPOLATION}}shadow_234: vec3<f32>,
    @location(12) {{SCENE_INTERPOLATION}}view_ts: vec3<f32>,
};

// B-235: Xenos's piecewise-linear gamma-to-linear curve on a raw (UNORM) sample, for textures the original fetches with
// the gamma sign. B-392: the SDK's PWLGammaToLinear exactly (mirrored in `pwl.rs`, with its tests): the stored 0..255
// value picks a slope k = 1, 2, 4 or 8 (joins at 64, 96, 192) and an offset, then the SDK adds trunc(lin * k / 1024) and
// divides by 1023, so white is 1.0 (the first version here divided by 1024 and left the top segment up to 0.8% low).
{{AB_DECLS}}
fn xe_pwl3(c: vec3<f32>) -> vec3<f32> {
    {{AB_PWL}}
    // Bit-identical to the select-per-segment form of 1.15 to 1.18 (which cost the T480's opaque pass 1.5 to 3 ms at 720p),
    // without its per-channel branches. g = 255 c is rounded to a float first, exactly as before. The segments (slopes 1, 2,
    // 4, 8, joined at 64, 96, 192) are a convex curve, so the old form's l = g k + o is the largest of four lines; g * k is exact
    // (k is a power of two), so each line equals the old one bit for bit, and the max equals the old pick because rounding is
    // monotone. The old round-down term l * k / 1024 is l / 256 for the three low slopes (the 1 and 2 segments stay under
    // 256, where both are 0) and l / 128 from l = 512 (g >= 192) up.
    // The min is a no-op (g <= 255) and must stay: without it the GPU compilers (seen on a GTX 1070) fold the slope into the
    // 255 and fuse s * 510 - 64 into one rounding, which moved l by an ulp in 0.8% of channels (a 1-step flip in about 4 pixels
    // per frame, up to 18 steps next to it with SMAA). `n1ffi/tests/pwl_gpu.rs` checks every f32 against the old form.
    let g = min(saturate(c) * 255.0, vec3<f32>(255.0));
    let l = max(max(g, g * 2.0 - 64.0), max(g * 4.0 - 256.0, g * 8.0 - 1024.0));
    let t = floor(l * select(vec3<f32>(1.0 / 256.0), vec3<f32>(1.0 / 128.0), l >= vec3<f32>(512.0)));
    return (l + t) * (1.0 / 1023.0);
}

fn xe_pwl(c: vec4<f32>) -> vec4<f32> {
    return vec4<f32>(xe_pwl3(c.rgb), c.a);
}

fn lm_sample(t: texture_2d<f32>, uv: vec2<f32>) -> vec3<f32> {
    let c = textureSample(t, lms, uv).rgb;
    if (LM_PWL) { return xe_pwl3(c); }
    return c;
}

fn vcol_map(c: vec4<f32>) -> vec4<f32> {
    // c = bytes in file order (A, R, G, B) read as unorm.
    let m = u32(g.tune2.x);
    if (m == 1u) { return c; }                       // as RGBA
    if (m == 2u) { return vec4<f32>(c.w, c.z, c.y, c.x); }  // BGRA from bytes
    return vec4<f32>(c.y, c.z, c.w, c.x);            // ARGB -> RGBA
}

fn light_at(idx: u32) -> vec3<f32> {
    // FColor bytes A,R,G,B -> unpack4x8unorm gives x=A, y=R, z=G, w=B. B-189: the port's vertex shader raises the
    // samples to the power 2.2 before the scales (vc255.x of capture f1938 draw 505), as the gamma fetch does for
    // texture lightmaps. g.tune3.w holds the exponent (BOTS_N1_ENVP=vlgamma=1 restores the old raw use).
    return pow(unpack4x8unorm(light[idx]).yzw, vec3<f32>(g.tune3.w));
}

// DYN_ON for code spliced in after the flags are filled in (the A/B build's `litloop`).
const LIT_DYN: bool = DYN_ON;

fn shadow_light_id(cached: vec4<u32>, slot: u32) -> u32 {
    return (cached[2u + slot / 4u] >> ((slot % 4u) * 8u)) & 0xffu;
}

// Which mask slots can light this instance at all: bit 8 + slot of `cached_shadow.y` is set by the renderer when the slot's
// light sphere reaches the instance's bounds. A slot whose light can't reach adds exactly zero, so it is skipped.
fn shadow_reach(cached: vec4<u32>) -> u32 {
    if (false{{AB_LIT_ALL}}) { return 0xffu; }
    if (false{{AB_LIT_NONE}}) { return 0u; }
    return (cached.y >> 8u) & 0xffu;
}

// Visibility of mask slot `slot` at vertex `vi`: the cooked per-vertex weight for a vertex mask, 1 otherwise.
fn cached_vis(cached: vec4<u32>, reach: u32, slot: u32, vi: u32) -> f32 {
    if (!DYN_ON || slot >= (cached.y & 0xffu) || ((reach >> slot) & 1u) == 0u) { return 1.0; }
    let base = light[cached.x + slot * 6u];
    if (base == 0xffffffffu || shadow_light_id(cached, slot) == 0xffu) { return 1.0; }
    return bitcast<f32>(light[cached.x + base + vi]);
}

@vertex
fn vs(@location(0) pos: vec3<f32>, @location(1) nrm: vec3<f32>, @location(2) tan: vec4<f32>,
      @location(3) uv0: vec2<f32>, @location(4) lm_uv: vec2<f32>, @location(5) col: vec4<f32>,
      @location(6) uv_sets: vec4<f32>,
      @builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32) -> VOut {
    return scene_vertex(pos, nrm, tan, uv0, lm_uv, col, uv_sets, vi, ii);
}

fn scene_vertex(pos: vec3<f32>, nrm: vec3<f32>, tan: vec4<f32>, uv0: vec2<f32>, lm_uv: vec2<f32>,
                col: vec4<f32>, uv_sets: vec4<f32>, vi: u32, ii: u32) -> VOut {
    let inst = instances[ii];
    var o: VOut;
    let wp = inst.model * vec4<f32>(pos, 1.0);
    o.wpos = wp.xyz;
    o.pos = g.view_proj * wp;
    let m3 = mat3x3<f32>(inst.model[0].xyz, inst.model[1].xyz, inst.model[2].xyz);
    o.nrm = normalize(m3 * nrm);
    o.tan = vec4<f32>(normalize(m3 * tan.xyz), tan.w);
    // Only shaders whose body reads the camera vector compute it; the others skip these cross products and the interpolant.
    // UE3's local vertex factory applies WorldToLocal to the camera ray before dotting it with the packed
    // tangent basis. Keep the ray unnormalized until after interpolation. The determinant's magnitude is
    // constant across the mesh and cancels there, but its sign matters for mirrored transforms.
    o.view_ts = vec3<f32>(0.0);
    if (VIEW_TS_ON) {
        let c0 = cross(m3[1], m3[2]);
        let det = dot(c0, m3[0]);
        let ray = g.cam_pos.xyz - wp.xyz;
        if (det == 0.0) {
            o.view_ts = vec3<f32>(dot(ray, o.tan.xyz), dot(ray, cross(o.nrm, o.tan.xyz) * tan.w), dot(ray, o.nrm));
        } else {
            let local_ray = vec3<f32>(dot(ray, c0), dot(ray, cross(m3[2], m3[0])), dot(ray, cross(m3[0], m3[1]))) * sign(det);
            // The upload flips tan.w for the Y/Z swizzle. Here the cross product is still in UE3 local space.
            let binormal = cross(nrm, tan.xyz) * -tan.w;
            o.view_ts = vec3<f32>(dot(local_ray, tan.xyz), dot(local_ray, binormal), dot(local_ray, nrm));
        }
    }
    // Material UV sets 1 and 2 (location 6) are read only by materials that sample them (UV_SETS_ON), so the other
    // draws fetch the same 60 bytes per vertex as before; the lightmap coordinates (location 4) are always read.
    let lm = lm_uv * inst.lm_xf.xy + inst.lm_xf.zw;
    if ((UV_SETS_ON{{AB_UV_ALL}}){{AB_UV_NONE}}) {
        o.uv = vec4<f32>(uv0, uv_sets.xy);
        o.uv2_lm = vec4<f32>(uv_sets.zw, lm);
    } else {
        o.uv = vec4<f32>(uv0, uv0);
        o.uv2_lm = vec4<f32>(uv0, lm);
    }
    o.vcol = vcol_map(col);
    o.l0 = vec3<f32>(0.0); o.l1 = vec3<f32>(0.0); o.l2 = vec3<f32>(0.0);
    if (LM_ON && inst.flags == 1u) {
        let b = 3u * u32(inst.light_base + i32(vi));
        o.l0 = light_at(b) * inst.sc0.xyz;
        o.l1 = light_at(b + 1u) * inst.sc1.xyz;
        o.l2 = light_at(b + 2u) * inst.sc2.xyz;
    }
    // Per-vertex mask visibility, one constant slot at a time: a loop writing `o.shadow_uv01[slot + 2u]` indexes the
    // outputs dynamically, which costs the T480 (UHD 620) about 10 ms a frame even when no instance has a mask.
    let reach = shadow_reach(inst.cached_shadow);
    o.shadow_uv01 = vec4<f32>(lm_uv, cached_vis(inst.cached_shadow, reach, 0u, vi), cached_vis(inst.cached_shadow, reach, 1u, vi));
    o.shadow_234 = vec3<f32>(cached_vis(inst.cached_shadow, reach, 2u, vi), cached_vis(inst.cached_shadow, reach, 3u, vi),
        cached_vis(inst.cached_shadow, reach, 4u, vi));
{{AB_LIT_LOOP_VS}}    o.inst = ii;
    return o;
}

struct FragIn {
    uv0: vec2<f32>,
    uv1: vec2<f32>,
    uv2: vec2<f32>,
    vcol: vec4<f32>,
    view: vec3<f32>,
    nrm: vec3<f32>,
    wpos: vec3<f32>,
    depth: f32,
    view_w: f32,          // B-327: planar view depth of the fragment (what UE3's PixelDepth and the depth buffer hold)
    scene_w: f32,         // B-327: planar view depth already in the depth buffer under this pixel (1e9: nothing)
{{DEST_COLOR_FIELD}}    view_ts: vec3<f32>,
    refl_ts: bool,        // B-261: ReflectionVector in tangent space about the material Normal (flag bit 4)
    fresnel_ts: bool,     // B-277: a Fresnel with a Normal input dots it with the tangent-space view (flag bit 5)
    light_ts: vec3<f32>,  // UE3 LightVector: the key light (sun or light environment directional), tangent space
};

struct MatOut {
    diffuse: vec3<f32>,
    specular: vec3<f32>,
    spec_power: f32,
    has_normal: bool,
    normal: vec3<f32>,
    emissive: vec3<f32>,
    opacity: f32,
    mask: f32,
{{DISTORTION_FIELD}}};

// Two-channel normal map (BC5/DXN): X and Y unpacked to [-1, 1]; Z rebuilt.
fn recon_z(v: vec4<f32>) -> vec4<f32> {
    return vec4<f32>(v.xy, sqrt(clamp(1.0 - dot(v.xy, v.xy), 0.0, 1.0)), v.w);
}

fn rotate_uv(uv: vec2<f32>, center: vec2<f32>, angle: f32) -> vec2<f32> {
    let s = sin(angle);
    let c = cos(angle);
    let d = uv - center;
    return center + vec2<f32>(d.x * c - d.y * s, d.x * s + d.y * c);
}

fn lightmap_basis(v: vec3<f32>) -> vec3<f32> {
    let b0 = vec3<f32>(0.0, 0.81649658, 0.57735027);
    let b1 = vec3<f32>(-0.70710678, -0.40824829, 0.57735027);
    let b2 = vec3<f32>(0.70710678, -0.40824829, 0.57735027);
    return vec3<f32>(dot(v, b0), dot(v, b1), dot(v, b2));
}

fn dir_light(c0: vec3<f32>, c1: vec3<f32>, c2: vec3<f32>, n: vec3<f32>) -> vec3<f32> {
    let d = max(lightmap_basis(n), vec3<f32>(0.0));
    let w = d * d;
    return c0 * w.x + c1 * w.y + c2 * w.z;
}

{{ENVLIGHT}}
{{SHADOW}}
fn dyn_light_one(id: u32, wpos: vec3<f32>, N: vec3<f32>) -> vec3<f32> {
    let a = dyn_lights[4u * id];
    let b = dyn_lights[4u * id + 1u];
    let c = dyn_lights[4u * id + 2u];
    let e = dyn_lights[4u * id + 3u];
    if (e.x == 2.0) { return b.rgb * max(dot(N, -c.xyz), 0.0); }
    var t = point_term(a, b, wpos, N);
    if (e.x > 0.5) {
        let L = normalize(a.xyz - wpos);
        let r = clamp((dot(-L, c.xyz) - c.w) * e.y, 0.0, 1.0);
        t = t * (r * r);
    }
    return t;
}

// B-244: a dynamic light's specular as the port's light pass draws it (PS 2a50cf68 on 50 Cent's body):
// pow(max(R.L, 1e-4), power) with R the view vector reflected about the normal, times the light's colour and distance
// falloff (no N.L) and the cone for spots. `x`: diffuse irradiance, `y`: specular (times the material's specular).
struct DynTerm { d: vec3<f32>, s: vec3<f32> };

fn dyn_light_spec(id: u32, wpos: vec3<f32>, N: vec3<f32>, V: vec3<f32>, power: f32) -> vec3<f32> {
    let a = dyn_lights[4u * id];
    let b = dyn_lights[4u * id + 1u];
    let c = dyn_lights[4u * id + 2u];
    let e = dyn_lights[4u * id + 3u];
    let R = reflect(-V, N);
    if (e.x == 2.0) { return b.rgb * pow(max(dot(R, -c.xyz), 1e-4), max(power, 1.0)); }
    let d = a.xyz - wpos;
    let x = dot(d, d) * a.w * a.w;
    if (x >= 1.0) { return vec3<f32>(0.0); }
    let L = d * inverseSqrt(max(dot(d, d), 1e-6));
    var att = (1.0 - x) * (1.0 - x);
    if (b.w > 0.0) { att = pow(1.0 - x, b.w); }
    if (e.x > 0.5) {
        let r = clamp((dot(-L, c.xyz) - c.w) * e.y, 0.0, 1.0);
        att = att * r * r;
    }
    return b.rgb * att * pow(max(dot(R, L), 1e-4), max(power, 1.0));
}

// `first`: the instance's first listed light is left out (B-244: the caller lit it with its own normal).
fn dyn_light_sum(ii: u32, wpos: vec3<f32>, N: vec3<f32>, first: bool, V: vec3<f32>, power: f32, spec: bool) -> DynTerm {
    var acc = DynTerm(vec3<f32>(0.0), vec3<f32>(0.0));
    let ids = inst_dyn[ii].x;
    for (var s = select(1u, 0u, first); s < 4u; s = s + 1u) {
        let id = (ids >> (8u * s)) & 0xFFu;
        if (id == 0xFFu) { break; }
        acc.d = acc.d + dyn_light_one(id, wpos, N);
        if (spec) { acc.s = acc.s + dyn_light_spec(id, wpos, N, V, power); }
    }
    return acc;
}

{{BODY}}

// One mask slot's light, added to `acc`. `slot` is a constant at every call (no dynamic texture or interpolant index), and
// the calls run in slot order, so the sums are the same as a loop's.
fn cached_light_one(acc: ptr<function, DynTerm>, i: VOut, cached: vec4<u32>, reach: u32, slot: u32, mask: texture_2d<f32>,
                    vis: f32, uv: vec2<f32>, dx: vec2<f32>, dy: vec2<f32>, N: vec3<f32>, V: vec3<f32>, power: f32, spec: bool) {
    if (slot >= (cached.y & 0xffu)) { return; }
    let id = shadow_light_id(cached, slot);
    if (id == 0xffu || ((reach >> slot) & 1u) == 0u) { return; }
    // Outside the light's radius both terms are exactly zero (point_term and dyn_light_spec return 0 for x >= 1, the
    // same expression), so the mask sample and the light are skipped there.
    let la = dyn_lights[4u * id];
    let ld = la.xyz - i.wpos;
    if (dot(ld, ld) * la.w * la.w >= 1.0 && !(false{{AB_LIT_ALL}})) { return; }
    let base = cached.x + slot * 6u;
    var visibility = vis;
    if (light[base] == 0xffffffffu) {
        let scale = vec2<f32>(bitcast<f32>(light[base + 1u]), bitcast<f32>(light[base + 2u]));
        let bias = vec2<f32>(bitcast<f32>(light[base + 3u]), bitcast<f32>(light[base + 4u]));
        let sample = textureSampleGrad(mask, lms, uv * scale + bias, dx * scale, dy * scale).r;
        // The point light shaders square the filtered atlas sample. ShadowMap1D stores the weight directly.
        visibility = sample * sample;
    }
    (*acc).d += dyn_light_one(id, i.wpos, N) * visibility;
    if (spec) { (*acc).s += dyn_light_spec(id, i.wpos, N, V, power) * visibility; }
}

fn cached_light_sum(i: VOut, cached: vec4<u32>, N: vec3<f32>, V: vec3<f32>, power: f32, spec: bool, dx: vec2<f32>, dy: vec2<f32>) -> DynTerm {
    let uv = i.shadow_uv01.xy;
    var acc: DynTerm;
    let reach = shadow_reach(cached);
    if (reach == 0u) { return acc; }
    cached_light_one(&acc, i, cached, reach, 0u, mask0, i.shadow_uv01.z, uv, dx, dy, N, V, power, spec);
    cached_light_one(&acc, i, cached, reach, 1u, mask1, i.shadow_uv01.w, uv, dx, dy, N, V, power, spec);
    cached_light_one(&acc, i, cached, reach, 2u, mask2, i.shadow_234.x, uv, dx, dy, N, V, power, spec);
    cached_light_one(&acc, i, cached, reach, 3u, mask3, i.shadow_234.y, uv, dx, dy, N, V, power, spec);
    cached_light_one(&acc, i, cached, reach, 4u, mask4, i.shadow_234.z, uv, dx, dy, N, V, power, spec);
    return acc;
}

{{AB_LIT_LOOP_DECLS}}
fn material_input(i: VOut, N: vec3<f32>, T0: vec3<f32>, B: vec3<f32>, V: vec3<f32>) -> FragIn {
    var fi: FragIn;
    fi.uv0 = i.uv.xy;
    fi.uv1 = i.uv.zw;
    fi.uv2 = i.uv2_lm.xy;
    fi.vcol = i.vcol;
    fi.view = V;
    fi.nrm = N;
    // WorldPosition uses UE3's z-up axes. xy ground projections use both horizontal axes.
    fi.wpos = i.wpos.xzy;
    fi.view_w = 1.0 / i.pos.w;
    // B-327: PixelDepth is the planar view depth (UE3's ScreenPosition.w); vol_n.w = 0 gives the distance to the eye.
    fi.depth = select(length(g.cam_pos.xyz - i.wpos), fi.view_w, g.vol_n.w > 0.5);
    fi.scene_w = SCENE_W_EXPR;
    fi.view_ts = normalize(i.view_ts);
    // B-189: TemplateBody_Mat and other skin materials bend their normal toward LightVector (a wrap).
    var Lk = g.sun_dir.xyz;
    if (DYN_ON && instances[i.inst].flags == 0u) {
        let ev0 = inst_dyn[i.inst].y;
        if (ev0 > 0u) { Lk = envs[13u * (ev0 - 1u)].xyz; }
    }
    fi.light_ts = vec3<f32>(dot(Lk, T0), dot(Lk, B), dot(Lk, N));
    fi.refl_ts = (u32(g.amb_up.w) & 16u) != 0u;
    fi.fresnel_ts = (u32(g.amb_up.w) & 32u) != 0u;
    return fi;
}

{{DISTORTION}}

{{GOD_MASK}}

// Two entry points: `fs` for draws whose instance has cached static lights that reach it, `fs_nomask` for every other
// draw. The cached light code costs the T480 (UHD 620) time even where it never runs (register pressure), so the draws
// that can't use it get a pipeline without it; their `cached` term is zero either way.
@fragment
fn fs(i: VOut, @builtin(front_facing) ff: bool) -> @location(0) vec4<f32> {
    return fs_body(i, ff, true);
}

@fragment
fn fs_nomask(i: VOut, @builtin(front_facing) ff: bool) -> @location(0) vec4<f32> {
    return fs_body(i, ff, false);
}

fn fs_body(i: VOut, ff: bool, masks: bool) -> vec4<f32> {
    let inst = instances[i.inst];
    // Gradients of the raw lightmap UV for the mask samples, taken here in uniform control flow.
    let mask_dx = dpdx(i.shadow_uv01.xy);
    let mask_dy = dpdy(i.shadow_uv01.xy);
    var N = normalize(i.nrm);
    if (!ff) { N = -N; }
    let T0 = normalize(i.tan.xyz - N * dot(N, i.tan.xyz));
    let B = cross(N, T0) * i.tan.w;
    let V = normalize(g.cam_pos.xyz - i.wpos);
    {{MATERIAL_INPUT}}
    let m = eval_material(fi);
    if (MASKED && m.mask < CLIP) { discard; }

    var nts = vec3<f32>(0.0, 0.0, 1.0);
    if (NMAP_ON && m.has_normal) {
        nts = normalize(mix(vec3<f32>(0.0, 0.0, 1.0), m.normal, g.tune2.z));
    }
    let Nw = normalize(T0 * nts.x + B * nts.y + N * nts.z);

    var irr: vec3<f32>;
    // B-189: light the port adds after its modulated shadows (the light environment's SH pass): not shadowed.
    var irr_post = vec3<f32>(0.0);
    var sun_vis = 1.0;
    // Specular key light: the sun, or the light environment's directional for env-lit objects (N12).
    var key_dir = g.sun_dir.xyz;
    var key_col = g.sun_col.rgb * g.sun_dir.w * select(1.0, 0.0, inst.sc0.w == 2.0);
    var key_env = false;  // B-245: the key light is a light environment's directional
    if (!LM_ON) {
        irr = vec3<f32>(0.55);
    } else if (inst.flags == 1u) {
        irr = dir_light(i.l0, i.l1, i.l2, nts) * g.tune.z;
        // Without the vertex specular (the launcher setting off) the sun lobe is lit as it was before it.
        if (!VTX_SPEC_HL) { sun_vis = clamp(dot(irr, vec3<f32>(0.3, 0.59, 0.11)) / max(g.tune2.y, 0.01), 0.0, 1.0); }
    } else if (inst.flags == 2u) {
        let c0 = lm_sample(lm0, i.uv2_lm.zw) * inst.sc0.xyz;
        let c1 = lm_sample(lm1, i.uv2_lm.zw) * inst.sc1.xyz;
        let c2 = lm_sample(lm2, i.uv2_lm.zw) * inst.sc2.xyz;
        irr = dir_light(c0, c1, c2, nts) * g.tune.x;
        sun_vis = clamp(dot(irr, vec3<f32>(0.3, 0.59, 0.11)) / max(g.tune2.y, 0.01), 0.0, 1.0);
    } else {
        let hemi = mix(g.amb_dn.rgb, g.amb_up.rgb, Nw.y * 0.5 + 0.5);
        irr = hemi + key_col * max(dot(Nw, key_dir), 0.0);
        let guest_sky = inst.sc1.w == 1.0;
        if (guest_sky || (g.dsky_up.w > 0.5 && (u32(g.amb_up.w) & 64u) != 0u)) {
            // B-328: the port's base pass for an object with no baked light and no light environment: only the lights that
            // reach dynamic objects. The skies by the squared half-Lambert of the normal against up, plus the sun's N.L
            // when it reaches them (`lightfeed::lightless_irradiance`). The sun's shadow map is not modelled.
            let wu = Nw.y * 0.5 + 0.5;
            let wd = 0.5 - Nw.y * 0.5;
            irr = wu * wu * select(g.dsky_up.rgb, inst.sc0.rgb, guest_sky)
                + wd * wd * select(g.dsky_dn.rgb, inst.sc1.rgb, guest_sky)
                + key_col * select(g.dsky_dn.w, 1.0, inst.sc0.w == 1.0) * max(dot(Nw, key_dir), 0.0);
        }
        if (DYN_ON) {
            let ev = inst_dyn[i.inst].y;
            if (ev > 0u) {
                irr = env_key(ev - 1u, i.wpos, Nw) * g.tune3.x + hemi * g.tune3.y;
                irr_post = env_sh(ev - 1u, Nw) * g.tune3.x;
                let dd = envs[13u * (ev - 1u)];
                key_dir = dd.xyz;
                key_col = envs[13u * (ev - 1u) + 1u].rgb * dd.w * g.tune3.x;
                key_env = true;
            }
        }
    }
    var dyn_s = vec3<f32>(0.0);   // B-244: dynamic lights' specular (flag bit 2)
    var dyn_shadowed = false;
    if (DYN_ON) {
        // B-244: the port draws each dynamic light as its own pass of the material, with LightVector = that light, so
        // a material that bends its normal toward LightVector (TemplateBody_Mat's wrap: the characters' rim light)
        // bends it toward each light. Flag bit 1: the instance's first listed light (its strongest) gets the material
        // normal evaluated for it; the rest keep the key light's. One extra material evaluation, and only for
        // materials that read LightVector (compiled in). Unconditional so the texture samples stay in uniform control flow.
        let dflags = u32(g.amb_up.w);
        let dspec = (dflags & 4u) != 0u && SPEC_ON && !UNLIT;
        var dyn = vec3<f32>(0.0);
        var first = true;
        if (USES_LIGHTVEC && NMAP_ON) {
            let ids = inst_dyn[i.inst].x;
            let id0 = ids & 0xFFu;
            var f1 = fi;
            if (id0 != 0xFFu) {
                let at = 4u * id0;
                let L1 = select(normalize(dyn_lights[at].xyz - i.wpos), -dyn_lights[at + 2u].xyz,
                                dyn_lights[at + 3u].x == 2.0);
                f1.light_ts = vec3<f32>(dot(L1, T0), dot(L1, B), dot(L1, N));
            }
            let m1 = eval_material(f1);
            var n1 = vec3<f32>(0.0, 0.0, 1.0);
            if (m1.has_normal) { n1 = normalize(mix(vec3<f32>(0.0, 0.0, 1.0), m1.normal, g.tune2.z)); }
            let N1 = normalize(T0 * n1.x + B * n1.y + N * n1.z);
            if ((dflags & 2u) != 0u && id0 != 0xFFu) {
                dyn = dyn_light_one(id0, i.wpos, N1);
                if (dspec) { dyn_s = m1.specular * dyn_light_spec(id0, i.wpos, N1, V, m1.spec_power); }
                first = false;
            }
        }
        let rest = dyn_light_sum(i.inst, i.wpos, Nw, first, V, m.spec_power, dspec);
        var cached: DynTerm;
        if (masks) { cached = cached_light_sum(i, inst.cached_shadow, Nw, V, m.spec_power, dspec, mask_dx, mask_dy); }{{AB_LIT_LOOP_FS}}
        dyn = (dyn + rest.d + cached.d) * g.tune3.z;
        dyn_s = (dyn_s + m.specular * (rest.s + cached.s)) * g.tune3.z * g.tune.y;
        // Flag bit 0: the port draws the dynamic-light passes after its modulated shadows, so they are not shadowed.
        if ((dflags & 1u) != 0u) { irr_post = irr_post + dyn; } else { irr = irr + dyn; dyn_shadowed = true; }
    }
    let flat_light = g.tune.w > 0.5 && g.tune.w < 1.5;
    if (flat_light) { irr = vec3<f32>(0.55); irr_post = vec3<f32>(0.0); }  // debug 1: flat light (materials only)
    // B-189: the port's modulated shadows multiply the scene colour drawn so far (opaque and masked only; translucency
    // comes after them). `shadow_mod` is 1 unless the renderer splices shadows in. B-205: it gets the pixel position
    // too, to skip shadows whose screen rectangle doesn't hold the pixel.
    var shm = vec3<f32>(1.0);
    if (SHADOW_RX) { shm = shadow_mod(i.inst, i.wpos, N, i.pos.xy); }
    var col = (m.diffuse * irr + m.emissive) * shm + m.diffuse * irr_post;
    col = col + dyn_s * select(vec3<f32>(1.0), shm, dyn_shadowed);
    if (g.tune.w > 1.5 && g.tune.w < 2.5) { col = (irr * shm + irr_post) * 0.5; }  // debug 2: the lighting alone (no material)
    if (g.tune.w > 2.5 && g.tune.w < 3.5) { col = Nw * 0.5 + 0.5; }  // debug 3: shading normal (Y-up world)
    if (g.tune.w > 3.5 && g.tune.w < 4.5) { col = select(vec3<f32>(1.0, 0.0, 0.0), vec3<f32>(0.0, 1.0, 0.0), ff); }  // debug 4: front faces green
    if (!UNLIT && SPEC_ON && !flat_light && LM_ON && inst.flags == 1u && VTX_SPEC_HL) {
        // MallExterior_MAT's retail base pass lights the reflection from all three vertex lightmap coefficients.
        // It projects the tangent reflection on the same basis as diffuse and raises each weight to SpecularPower + 1.
        let r = reflect(-fi.view_ts, nts);
        let w = pow(clamp(lightmap_basis(r), vec3<f32>(1e-4), vec3<f32>(1.0)), vec3<f32>(m.spec_power + 1.0));
        col += m.specular * (i.l0 * w.x + i.l1 * w.y + i.l2 * w.z) * g.tune.z * g.tune.y * shm;
    } else if (!UNLIT && SPEC_ON && !flat_light) {
        let H = normalize(key_dir + V);
        var sp = pow(max(dot(Nw, H), 0.0), max(m.spec_power, 1.0)) * max(dot(Nw, key_dir), 0.0);
        // B-245 (flag bit 3): a light environment's directional pass in the port (PS 8a36feff, TemplateBody_Mat) is
        // Phong, pow(max(saturate(R.L), 1e-4), power) with R the view vector reflected about the shading normal, and
        // no N.L. Blinn N.H at the same power is a far wider lobe: a blue-grey sheen over the characters' skin.
        if (key_env && (u32(g.amb_up.w) & 8u) != 0u) {
            sp = pow(max(clamp(dot(reflect(-V, Nw), key_dir), 0.0, 1.0), 1e-4), max(m.spec_power, 1.0)) * g.sun_col.w;
        }
        col = col + m.specular * key_col * sp * sun_vis * g.tune.y * shm;
    } else if (UNLIT) {
        col = m.emissive;
    }
    if (FOG_ON) { col = apply_fog(col, i.wpos, FOG_MODE); }
    return vec4<f32>(col, OPACITY_EXPR);
}
