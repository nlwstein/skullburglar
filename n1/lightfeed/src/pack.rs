//! GPU-ready packing of the feed's lights (plain Rust, `bytemuck`-free: flat `f32` / `u32` arrays).
//!
//! Layout (mirrors `matdef/src/scene.wgsl`):
//! - dynamic light, 4 x vec4: `[pos.xyz, 1/radius] [rgb, falloff] [axis.xyz, cos_outer] [kind, 1/(cos_inner - cos_outer), 0, 0]`
//!   Kind is 0 for a point, 1 for a spot or 2 for a directional. A directional uses only its color and travel axis.
//! - light environment, 13 x vec4: `[to_light.xyz, on] [dir rgb, 0] [pos.xyz, 1/radius] [pt rgb, falloff] [sh coefficient i rgb, 0] x9`
//! - per-instance word pair: `[four 8-bit light indices (0xFF = none), environment index + 1 (0 = none)]`

use crate::{EnvShadow, Frame, Kind, Light, LightEnv, swz};

pub const MAX_LIGHTS: usize = 64;
pub const MAX_ENVS: usize = 256;
pub const LIGHT_F32: usize = 16;
pub const ENV_F32: usize = 52;
pub const LISTED: usize = 4;
pub const DIRECTIONAL: f32 = 2.0;

/// `ue3_gamma` (B-230): use the colour UE3's light pass uses ([`Light::ue3_color`]) instead of the plain
/// `LightColor / 255 * Brightness`.
pub fn pack_light(l: &Light, ue3_gamma: bool) -> [f32; LIGHT_F32] {
    let kind = match l.kind {
        Kind::Directional => DIRECTIONAL,
        Kind::Spot => 1.0,
        _ => 0.0,
    };
    let color = if ue3_gamma { l.ue3_color() } else { l.color };
    let co = l.outer_deg.to_radians().cos();
    let ci = l.inner_deg.to_radians().cos().max(co + 1e-4);
    [
        l.pos[0], l.pos[1], l.pos[2], 1.0 / l.radius.max(1e-3),
        color[0], color[1], color[2], l.falloff,
        l.travel[0], l.travel[1], l.travel[2], co,
        kind, 1.0 / (ci - co), 0.0, 0.0,
    ]
}

pub fn pack_env(e: &LightEnv) -> [f32; ENV_F32] {
    pack_env_with(e, false)
}

/// `ue3_gamma` (B-245): the environment's directional, point and SH light colours as UE3 uses them,
/// `pow(LightColor / 255, 2.2) * Brightness` ([`Light::ue3_env_color`]). The port's directional pass (PS 8a36feff on
/// 50 Cent at 71515) has LightColor (255, 202, 143), Brightness 5.362 in c5 as (5.362, 3.212, 1.502), not the plain
/// (5.362, 4.248, 3.007): the plain colour is twice as blue, which turned the characters' skin blue-grey.
pub fn pack_env_with(e: &LightEnv, ue3_gamma: bool) -> [f32; ENV_F32] {
    let col = |l: &Light| if ue3_gamma { l.ue3_env_color() } else { l.color };
    let mut o = [0f32; ENV_F32];
    if let Some(d) = e.directional.as_ref().filter(|d| d.enabled) {
        // to-light is the opposite of the travel direction
        o[0..3].copy_from_slice(&[-d.travel[0], -d.travel[1], -d.travel[2]]);
        o[3] = 1.0;
        o[4..7].copy_from_slice(&col(d));
    }
    if let Some(p) = e.point.as_ref().filter(|p| p.enabled && p.radius > 0.0) {
        o[8..11].copy_from_slice(&p.pos);
        o[11] = 1.0 / p.radius;
        o[12..15].copy_from_slice(&col(p));
        o[15] = p.falloff;
    }
    if let Some((l, c)) = e.sh.as_ref().filter(|s| s.enabled).and_then(|s| s.sh.as_ref().map(|c| (s, c))) {
        // An SH light's colour times brightness scales its coefficients.
        let lc = col(l);
        for i in 0..9 {
            for ch in 0..3 {
                o[16 + i * 4 + ch] = c[ch][i] * lc[ch];
            }
        }
    }
    o
}

/// Everything the renderer uploads per frame.
#[derive(Clone, Debug, Default)]
pub struct DynFrame {
    pub lights: Vec<[f32; LIGHT_F32]>,
    /// The GUID of each packed light, in light-buffer order.
    pub light_guids: Vec<[u32; 4]>,
    pub envs: Vec<[f32; ENV_F32]>,
    /// Environment owners, same order as `envs`.
    pub env_owners: Vec<String>,
    /// Environment point-light positions, same order (for nearest-environment joins).
    pub env_pos: Vec<Option<[f32; 3]>>,
    /// B-189: each environment's modulated shadow, same order.
    pub env_shadows: Vec<Option<EnvShadow>>,
}

impl DynFrame {
    /// `max_lights` of 0 turns level dynamic lights off (the low-end setting).
    pub fn from_frame(fr: &Frame, max_lights: usize, with_envs: bool) -> DynFrame {
        DynFrame::from_frame_with(fr, max_lights, with_envs, true)
    }

    /// `ue3_gamma` (B-230, on by default): level dynamic lights get UE3's sRGB-decoded colour ([`Light::ue3_color`]).
    pub fn from_frame_with(fr: &Frame, max_lights: usize, with_envs: bool, ue3_gamma: bool) -> DynFrame {
        DynFrame::from_frame_env(fr, max_lights, with_envs, ue3_gamma, false)
    }

    /// As [`DynFrame::from_frame_with`]; `env_gamma` (B-245) packs the light environments with UE3's colours too
    /// ([`pack_env_with`]).
    pub fn from_frame_env(fr: &Frame, max_lights: usize, with_envs: bool, ue3_gamma: bool, env_gamma: bool) -> DynFrame {
        DynFrame::from_frame_opts(fr, max_lights, with_envs, ue3_gamma, env_gamma, None)
    }

    /// As [`DynFrame::from_frame_env`]. `dynamic_only` (B-345, the stylized counter-kill) also packs the lights that
    /// light only dynamic objects (`Dynamic` channel on, `Static` off), the kill's spot lights for its fighters, with
    /// their colour times the given scale. Outside the kill (`None`) they are left out, as such lights are already in
    /// the characters' light environments.
    pub fn from_frame_opts(
        fr: &Frame,
        max_lights: usize,
        with_envs: bool,
        ue3_gamma: bool,
        env_gamma: bool,
        dynamic_only: Option<f32>,
    ) -> DynFrame {
        let mut d = DynFrame::default();
        let keep = |l: &&Light| l.affects_static || (dynamic_only.is_some_and(|k| k > 0.0) && l.affects_dynamic);
        for l in fr.dynamic.iter().filter(keep).take(max_lights.min(MAX_LIGHTS)) {
            let mut p = pack_light(l, ue3_gamma);
            if !l.affects_static {
                let k = dynamic_only.unwrap_or(1.0);
                for c in &mut p[4..7] {
                    *c *= k;
                }
            }
            d.lights.push(p);
            d.light_guids.push(l.guid);
        }
        if with_envs {
            for e in fr.envs.iter().take(MAX_ENVS) {
                d.envs.push(pack_env_with(e, env_gamma));
                d.env_owners.push(e.owner.clone());
                d.env_pos.push(e.position());
                d.env_shadows.push(e.shadow());
            }
        }
        d
    }

    pub fn env_for_owner(&self, owner: &str) -> Option<usize> {
        self.env_owners.iter().position(|o| o == owner)
    }

    pub fn nearest_env(&self, p: [f32; 3], max_dist: f32) -> Option<usize> {
        let mut best: Option<(usize, f32)> = None;
        for (i, q) in self.env_pos.iter().enumerate() {
            let Some(q) = q else { continue };
            let d = ((q[0] - p[0]).powi(2) + (q[1] - p[1]).powi(2) + (q[2] - p[2]).powi(2)).sqrt();
            if d <= max_dist && best.is_none_or(|(_, bd)| d < bd) {
                best = Some((i, d));
            }
        }
        best.map(|x| x.0)
    }

    /// Per-instance `[light indices, env + 1]` words for instances given as (centre, radius) spheres (Y-up) and an
    /// optional environment each. Keeps the `LISTED` strongest overlapping lights per instance.
    pub fn instance_words<I: IntoIterator<Item = usize>>(
        &self,
        spheres: &[([f32; 3], f32)],
        env_of: impl Fn(usize) -> Option<usize>,
        has_shadow_mask: impl Fn(usize, usize) -> bool,
        extra: &[[f32; LIGHT_F32]],
        extra_ids: impl Fn(usize) -> I,
        max_listed: usize,
    ) -> Vec<[u32; 2]> {
        let k = max_listed.min(LISTED);
        spheres
            .iter()
            .enumerate()
            .map(|(i, (c, r))| {
                let mut cand: Vec<(f32, usize)> = vec![];
                if k > 0 {
                    let receiver_lights = extra_ids(i).into_iter().filter_map(|id| {
                        let index = id.checked_sub(self.lights.len())?;
                        Some((id, extra.get(index)?))
                    });
                    for (li, l) in self.lights.iter().enumerate().chain(receiver_lights) {
                        if has_shadow_mask(i, li) {
                            continue;
                        }
                        let luma = l[4] * 0.3 + l[5] * 0.59 + l[6] * 0.11;
                        if l[12] == DIRECTIONAL {
                            cand.push((luma, li));
                            continue;
                        }
                        let rad = 1.0 / l[3];
                        let d = ((l[0] - c[0]).powi(2) + (l[1] - c[1]).powi(2) + (l[2] - c[2]).powi(2)).sqrt();
                        if d < rad + r {
                            let strength = luma * crate::point_attenuation((d - r).max(0.0), rad, l[7].max(1.0));
                            cand.push((strength, li));
                        }
                    }
                    cand.sort_by(|a, b| b.0.total_cmp(&a.0));
                }
                let mut w = 0xFFFF_FFFFu32;
                for (s, (_, li)) in cand.iter().take(k).enumerate() {
                    w = (w & !(0xFF << (8 * s))) | ((*li as u32) << (8 * s));
                }
                [w, env_of(i).map(|e| e as u32 + 1).unwrap_or(0)]
            })
            .collect()
    }
}

#[cfg(test)]
#[test]
fn cached_masks_leave_room_for_other_lights() {
    let point = |brightness| {
        let mut l = [0.0; LIGHT_F32];
        l[3] = 1.0;
        l[4..7].fill(brightness);
        l[7] = 2.0;
        l
    };
    let frame = DynFrame { lights: vec![point(2.0), point(1.0)], ..Default::default() };
    let spheres = [([0.0; 3], 1.0); 2];
    let words = frame.instance_words(&spheres, |_| None, |instance, light| instance == 0 && light == 0, &[], |_| [], 1);
    assert_eq!(words, [[0xffff_ff01, 0], [0xffff_ff00, 0]]);
}

#[cfg(test)]
#[test]
fn extra_lights_are_ranked_for_their_registered_receiver() {
    let extra = [1.0, 2.0, 3.0, 4.0, 5.0].map(|brightness| {
        let mut light = [0.0; LIGHT_F32];
        light[3] = 1.0;
        light[4..7].fill(brightness);
        light[7] = 2.0;
        light
    });
    let frame = DynFrame::default();
    let spheres = [([0.0; 3], 1.0); 2];
    let words = frame.instance_words(&spheres, |_| None, |_, _| false, &extra,
        |i| 0..if i == 0 { extra.len() } else { 0 }, LISTED);
    assert_eq!(words, [[0x0102_0304, 0], [u32::MAX, 0]]);
}

#[cfg(test)]
#[test]
fn directional_fill_follows_its_receiver_without_a_radius() {
    let mut packed = [0.0; LIGHT_F32];
    packed[3] = 1.0;
    packed[4..7].copy_from_slice(&[0.2, 0.15, 0.1]);
    packed[12] = DIRECTIONAL;
    let frame = DynFrame::default();
    let spheres = [([10000.0, 3000.0, 300.0], 10.0); 2];
    let words = frame.instance_words(&spheres, |_| None, |_, _| false, &[packed],
                                     |i| 0..usize::from(i == 0), LISTED);
    assert_eq!(words, [[0xffff_ff00, 0], [u32::MAX, 0]]);
}

/// Convenience: Y-up point from a UE3 position.
pub fn ue_to_yup(v: [f32; 3]) -> [f32; 3] {
    swz(v)
}
