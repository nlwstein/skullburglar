// Stretching can push the mesh past its original silhouette where the depth buffer contains background.
// Sample the material's opacity mask so holes in meshes like the chain-link fences stay open.
fn velocity_cutout(o: VOut, previous_input: vec4<f32>) -> VOut {
    let v = velocity_vertex(o.pos, o.wpos, o.nrm.xzy, previous_input);
    var coverage = o;
    coverage.pos = v.position;
    // The opacity mask doesn't use the lightmap coefficients.
    coverage.l0 = vec3<f32>(v.velocity, 0.0);
    return coverage;
}

@vertex
fn vs_velocity_masked(@location(0) pos: vec3<f32>, @location(1) nrm: vec3<f32>, @location(2) tan: vec4<f32>,
                      @location(3) uv0: vec2<f32>, @location(4) lm_uv: vec2<f32>, @location(5) col: vec4<f32>,
                      @location(6) uv_sets: vec4<f32>, @builtin(vertex_index) vi: u32,
                      @builtin(instance_index) ii: u32) -> VOut {
    return velocity_cutout(scene_vertex(pos, nrm, tan, uv0, lm_uv, col, uv_sets, vi, ii), vec4<f32>(pos, 1.0));
}

@vertex
fn vs_velocity_masked_skin(@location(0) pos: vec3<f32>, @location(1) nrm: vec3<f32>, @location(2) uv: vec2<f32>,
                           @location(3) bi: vec4<u32>, @location(4) bw: vec4<f32>,
                           @location(5) tn: vec4<f32>, @builtin(instance_index) ii: u32) -> VOut {
    let o = skin_vertex(pos, nrm, uv, bi, bw, tn, ii);
    return velocity_cutout(o, vec4<f32>(o.wpos.xzy, 1.0));
}

@fragment
fn fs_velocity_masked(i: VOut, @builtin(front_facing) ff: bool) -> @location(0) vec2<f32> {
    clip_material_mask(i, ff);
    return encode_velocity(i.l0.xy);
}
