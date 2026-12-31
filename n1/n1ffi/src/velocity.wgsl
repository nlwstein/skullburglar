// Draw the velocity meshes with the same transforms and bones as the scene pass.
// That lets scene depth reject pixels where a cutout left a hole.
struct G { view_proj: mat4x4<f32> };
struct Instance {
    model: mat4x4<f32>,
    light_base: i32,
    flags: u32,
    p1: u32,
    p2: u32,
    sc0: vec4<f32>,
    sc1: vec4<f32>,
    sc2: vec4<f32>,
    lm_xf: vec4<f32>,
    cached_shadow: vec4<u32>,
};
{{VELOCITY_COMMON}}
@group(0) @binding(0) var<uniform> g: G;
@group(0) @binding(1) var<storage, read> instances: array<Instance>;
@group(0) @binding(6) var<storage, read> bones: array<mat4x4<f32>>;

@vertex
fn vs_static(@location(0) pos: vec3<f32>, @location(1) nrm: vec3<f32>,
             @builtin(instance_index) ii: u32) -> VelocityOut {
    let local = vec4<f32>(pos, 1.0);
    let m = instances[ii].model;
    let world = m * local;
    return velocity_vertex(g.view_proj * world, world.xyz, (m * vec4<f32>(nrm, 0.0)).xzy, local);
}

@vertex
fn vs_skin(@location(0) pos: vec3<f32>, @location(1) nrm: vec3<f32>, @location(3) bi: vec4<u32>, @location(4) bw: vec4<f32>,
           @builtin(instance_index) ii: u32) -> VelocityOut {
    let base = instances[ii].p1;
    let m = bones[base + bi.x] * bw.x + bones[base + bi.y] * bw.y + bones[base + bi.z] * bw.z + bones[base + bi.w] * bw.w;
    let local = vec4<f32>(pos, 1.0);
    let world = (m * local).xyz;
    var previous = vec4<f32>(world, 1.0);
    // Enhanced stores the previous frame's bones after the current palettes.
    // Classic uses the current bones for both frames.
    if (motion.previous_pose >= 2u) {
        let b = motion.previous_pose - 2u;
        let old = bones[b + bi.x] * bw.x + bones[b + bi.y] * bw.y + bones[b + bi.z] * bw.z + bones[b + bi.w] * bw.w;
        previous = vec4<f32>((old * local).xyz, 1.0);
    }
    return velocity_vertex(g.view_proj * vec4<f32>(world.xzy, 1.0), world.xzy,
                           (m * vec4<f32>(nrm, 0.0)).xyz, previous);
}

@fragment
fn fs_velocity(i: VelocityOut) -> @location(0) vec2<f32> {
    return encode_velocity(i.velocity);
}
