// Same-frame A/B feature `litloop` (ab.rs): the cached static light code as it was before its loops were unrolled into constant
// slots. Only in the A/B build's scene shader; never in a shipping one.
// {{VS}}
    if ((ab_pc.flags & 32768u) != 0u) {
    o.shadow_uv01 = vec4<f32>(lm_uv, 1.0, 1.0);
    o.shadow_234 = vec3<f32>(1.0);
    let reach = shadow_reach(inst.cached_shadow);
    if (LIT_DYN && reach != 0u) {
        for (var slot = 0u; slot < (inst.cached_shadow.y & 0xffu); slot++) {
            let base = light[inst.cached_shadow.x + slot * 6u];
            if (((reach >> slot) & 1u) != 0u && base != 0xffffffffu && shadow_light_id(inst.cached_shadow, slot) != 0xffu) {
                let visibility = bitcast<f32>(light[inst.cached_shadow.x + base + vi]);
                if (slot < 2u) { o.shadow_uv01[slot + 2u] = visibility; }
                else { o.shadow_234[slot - 2u] = visibility; }
            }
        }
    }
    }
// {{FS}}
fn cached_shadow_tex(slot: u32, uv: vec2<f32>, dx: vec2<f32>, dy: vec2<f32>) -> f32 {
    switch (slot) {
        case 0u: { return textureSampleGrad(mask0, lms, uv, dx, dy).r; }
        case 1u: { return textureSampleGrad(mask1, lms, uv, dx, dy).r; }
        case 2u: { return textureSampleGrad(mask2, lms, uv, dx, dy).r; }
        case 3u: { return textureSampleGrad(mask3, lms, uv, dx, dy).r; }
        default: { return textureSampleGrad(mask4, lms, uv, dx, dy).r; }
    }
}

fn cached_light_sum_loop(i: VOut, cached: vec4<u32>, N: vec3<f32>, V: vec3<f32>, power: f32, spec: bool) -> DynTerm {
    let uv = i.shadow_uv01.xy;
    let dx = dpdx(uv);
    let dy = dpdy(uv);
    var acc: DynTerm;
    let reach = shadow_reach(cached);
    if (reach == 0u) { return acc; }
    for (var slot = 0u; slot < (cached.y & 0xffu); slot++) {
        let id = shadow_light_id(cached, slot);
        if (id == 0xffu || ((reach >> slot) & 1u) == 0u) { continue; }
        // Outside the light's radius both terms are exactly zero (point_term and dyn_light_spec return 0 for x >= 1, the
        // same expression), so the mask sample and the light are skipped there.
        let la = dyn_lights[4u * id];
        let ld = la.xyz - i.wpos;
        if (dot(ld, ld) * la.w * la.w >= 1.0 && !(false{{AB_LIT_ALL}})) { continue; }
        let base = cached.x + slot * 6u;
        var visibility = 1.0;
        if (light[base] == 0xffffffffu) {
            let scale = vec2<f32>(bitcast<f32>(light[base + 1u]), bitcast<f32>(light[base + 2u]));
            let bias = vec2<f32>(bitcast<f32>(light[base + 3u]), bitcast<f32>(light[base + 4u]));
            let sample = cached_shadow_tex(slot, uv * scale + bias, dx * scale, dy * scale);
            // The point light shaders square the filtered atlas sample. ShadowMap1D stores the weight directly.
            visibility = sample * sample;
        } else if (slot < 2u) {
            visibility = i.shadow_uv01[slot + 2u];
        } else {
            visibility = i.shadow_234[slot - 2u];
        }
        acc.d += dyn_light_one(id, i.wpos, N) * visibility;
        if (spec) { acc.s += dyn_light_spec(id, i.wpos, N, V, power) * visibility; }
    }
    return acc;
}

