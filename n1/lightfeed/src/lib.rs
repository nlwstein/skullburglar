//! N10: lights, fog and post settings from a scene-feed frame, as plain Rust (no wgpu types).
//!
//! Everything is in the renderer's Y-up space: a UE3 vector (x, y, z) becomes (x, z, y). Colours are linear
//! `LightColor / 255 * Brightness`, the same convention N8 used for the sun (it matched the port).
//!
//! What UE3 does, and what this mirrors:
//! - **Baked lights** (`UseDirectLightMap`, or class `STATIC_AFFECTING`) are already in the lightmaps and vertex
//!   light, so static meshes must not light them again.
//! - **Dynamic objects** (characters, movers) are lit by their `DynamicLightEnvironmentComponent`'s three composite
//!   lights: one directional, one point and one spherical-harmonic light. Those come tagged with `LightEnvironment`.
//! - **Level lights that are neither** (muzzle flashes, spawned or scripted lights) are real dynamic lights and
//!   affect static meshes too.

use anyhow::{Context, Result};
use serde_json::Value;
use std::collections::BTreeMap;

pub mod bin;
pub mod pack;
pub mod post;
pub use post::{PostFeed, ToneMap};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Kind {
    Point,
    Spot,
    Directional,
    Sh,
    Sky,
}

impl Kind {
    /// B-230/B-245: the kinds whose raw `LightColor / 255` the feed carries in [`Light::raw`] (sky lights use that slot
    /// for their lower colour).
    pub fn carries_raw(self) -> bool {
        !matches!(self, Kind::Sky)
    }
}

#[derive(Clone, Debug)]
pub struct Light {
    pub guid: [u32; 4],
    /// The feed's packed lighting channels, except bInitialized. Feeds without a mask allow all channels.
    pub channels: u32,
    pub kind: Kind,
    pub name: String,
    /// `LightEnvironment` component path when this is one of a dynamic light environment's composite lights.
    pub env: Option<String>,
    pub enabled: bool,
    /// Linear RGB times Brightness.
    pub color: [f32; 3],
    /// World position (point and spot), Y-up.
    pub pos: [f32; 3],
    /// Direction the light travels (directional) or points (spot axis), Y-up, unit length.
    pub travel: [f32; 3],
    pub radius: f32,
    pub falloff: f32,
    pub inner_deg: f32,
    pub outer_deg: f32,
    /// Built into lightmaps / vertex light: must not be applied again to static meshes.
    pub baked: bool,
    pub cast_dynamic_shadows: bool,
    /// Marks the directional light used for the feed's per-primitive volume checks.
    pub selected_sun: bool,
    pub affects_static: bool,
    pub affects_dynamic: bool,
    /// B-328: `bUseVolumes`: a sky light that only lights primitives inside its light volumes (the level's other skies
    /// light everything). Zero from a host that doesn't carry it.
    pub use_volumes: bool,
    /// Sky light lower hemisphere colour times LowerBrightness.
    pub lower: [f32; 3],
    /// B-230: point and spot lights: raw `LightColor / 255` (no brightness), or zeros when the feed doesn't carry it
    /// (older hosts). B-245: directional and SH lights too (light environments' lights). UE3 turns an FColor into a linear colour through its sRGB table (`pow(c / 255, 2.2)`) before
    /// multiplying by Brightness; `color` is the plain `LightColor / 255 * Brightness` (see [`Light::ue3_color`]).
    pub raw: [f32; 3],
    /// B-249: sky lights: raw `LowerColor / 255` (zeros when the feed doesn't carry it); `raw` holds their raw
    /// `LightColor / 255` when it does. UE3 decodes both through sRGB before the brightness, like every light colour.
    pub raw_lower: [f32; 3],
    /// SH light: 9 coefficients per channel (R, G, B), `WorldSpaceIncidentLighting`, still in UE3 axes.
    pub sh: Option<[[f32; 9]; 3]>,
    /// B-189: `CastShadows` and `LightShadowMode == LightShadow_Modulate` (a light environment's shadow light).
    pub cast_shadows: bool,
    pub modulated: bool,
    /// `ModShadowColor` (linear, as stored), `ModShadowFadeoutExponent`, `ShadowFalloffExponent` and
    /// `MinShadowFalloffRadius` (the distance from the light where the modulated shadow starts to fade out).
    pub mod_shadow: [f32; 3],
    pub mod_fade_exp: f32,
    pub shadow_falloff_exp: f32,
    pub min_shadow_falloff_radius: f32,
}

/// UE3 axes (x, y, z up) to the renderer's Y-up.
pub fn swz(v: [f32; 3]) -> [f32; 3] {
    [v[0], v[2], v[1]]
}

fn f(v: &Value, k: &str, d: f32) -> f32 {
    v.get(k).and_then(Value::as_f64).map(|x| x as f32).unwrap_or(d)
}
fn b(v: &Value, k: &str) -> bool {
    v.get(k).and_then(Value::as_bool).unwrap_or(false)
}
fn col(v: &Value, k: &str) -> [f32; 3] {
    v.get(k)
        .and_then(Value::as_array)
        .map(|a| {
            let g = |i: usize| a.get(i).and_then(Value::as_f64).unwrap_or(0.0) as f32 / 255.0;
            [g(0), g(1), g(2)]
        })
        .unwrap_or([0.0; 3])
}
fn mat(v: &Value) -> Option<[f32; 16]> {
    let a = v.as_array()?;
    if a.len() != 16 {
        return None;
    }
    let mut m = [0f32; 16];
    for (i, x) in a.iter().enumerate() {
        m[i] = x.as_f64()? as f32;
    }
    Some(m)
}
fn norm(v: [f32; 3]) -> [f32; 3] {
    let l = (v[0] * v[0] + v[1] * v[1] + v[2] * v[2]).sqrt().max(1e-9);
    [v[0] / l, v[1] / l, v[2] / l]
}

impl Light {
    pub fn parse(l: &Value) -> Option<Light> {
        let class = l.get("class")?.as_str()?;
        let kind = match class {
            "PointLightComponent" => Kind::Point,
            "SpotLightComponent" => Kind::Spot,
            "DirectionalLightComponent" => Kind::Directional,
            "SphericalHarmonicLightComponent" => Kind::Sh,
            "SkyLightComponent" => Kind::Sky,
            _ => return None,
        };
        let p = l.get("props")?;
        let m = mat(p.get("LightToWorld")?)?;
        let brightness = f(p, "Brightness", 1.0);
        let c = col(p, "LightColor");
        let class_aff = p.get("LightAffectsClassification").and_then(Value::as_str).unwrap_or("");
        let ch = p.get("LightingChannels");
        let chan = |k: &str| ch.map(|c| b(c, k)).unwrap_or(true);
        let baked = b(p, "UseDirectLightMap") || class_aff == "LAC_STATIC_AFFECTING";
        let lb = f(p, "LowerBrightness", 0.0);
        let sh = p.get("WorldSpaceIncidentLighting").and_then(|w| {
            let mut out = [[0f32; 9]; 3];
            for (ci, k) in ["R", "G", "B"].iter().enumerate() {
                let v = w.get(*k)?.get("V")?.as_array()?;
                for i in 0..9 {
                    out[ci][i] = v.get(i)?.as_f64()? as f32;
                }
            }
            Some(out)
        });
        Some(Light {
            channels: ch.and_then(|c| c.get("Mask")).and_then(Value::as_u64).map_or(u32::MAX, |m| m as u32),
            guid: ["A", "B", "C", "D"].map(|k| {
                p.get("LightGuid").and_then(|g| g.get(k)).and_then(Value::as_i64).unwrap_or(0) as u32
            }),
            kind,
            name: l.get("name").and_then(Value::as_str).unwrap_or("").to_string(),
            env: p.get("LightEnvironment").and_then(Value::as_str).map(str::to_string),
            enabled: b(p, "bEnabled"),
            color: [c[0] * brightness, c[1] * brightness, c[2] * brightness],
            // A sky light has no position or direction (the binary feed reuses those slots for its raw colours, B-249).
            pos: if kind == Kind::Sky { [0.0; 3] } else { swz([m[12], m[13], m[14]]) },
            travel: if kind == Kind::Sky { [0.0; 3] } else { norm(swz([m[8], m[9], m[10]])) },
            radius: f(p, "Radius", 0.0),
            falloff: f(p, "FalloffExponent", 2.0),
            inner_deg: f(p, "InnerConeAngle", 0.0),
            outer_deg: f(p, "OuterConeAngle", 44.0),
            baked,
            cast_dynamic_shadows: b(p, "CastDynamicShadows"),
            selected_sun: false,
            affects_static: chan("Static"),
            affects_dynamic: chan("Dynamic"),
            use_volumes: b(p, "bUseVolumes"),
            lower: {
                let lc = col(p, "LowerColor");
                [lc[0] * lb, lc[1] * lb, lc[2] * lb]
            },
            raw: if kind.carries_raw() || kind == Kind::Sky { c } else { [0.0; 3] },
            raw_lower: if kind == Kind::Sky { col(p, "LowerColor") } else { [0.0; 3] },
            sh,
            cast_shadows: b(p, "CastShadows"),
            modulated: p.get("LightShadowMode").and_then(Value::as_str) == Some("LightShadow_Modulate"),
            mod_shadow: p
                .get("ModShadowColor")
                .and_then(Value::as_array)
                .map(|a| {
                    let g = |i: usize| a.get(i).and_then(Value::as_f64).unwrap_or(1.0) as f32;
                    [g(0), g(1), g(2)]
                })
                .unwrap_or([1.0; 3]),
            mod_fade_exp: f(p, "ModShadowFadeoutExponent", 3.0),
            shadow_falloff_exp: f(p, "ShadowFalloffExponent", 2.0),
            min_shadow_falloff_radius: f(p, "MinShadowFalloffRadius", 0.0),
        })
    }

    /// B-328: whether this light reaches a dynamic primitive that stands in none of the level's light volumes (UE3's
    /// affecting rule for an object with no baked light and no light environment): the light is enabled, its `Dynamic`
    /// lighting channel is on, and it isn't limited to light volumes (`bUseVolumes`, whose inclusion volumes such a
    /// primitive is not in). Chapter 72545's five skies: two pass, two have `Dynamic` off and one has `bUseVolumes`,
    /// and the port's base pass for a lightless object sums exactly the two. The sun passes too.
    pub fn reaches_dynamic(&self) -> bool {
        self.enabled && self.affects_dynamic && !self.use_volumes
    }

    /// Short owner label of a light environment component path (the actor before `.DynamicLightEnvironmentComponent_N`).
    pub fn env_owner(env: &str) -> &str {
        let head = env.split(".DynamicLightEnvironmentComponent").next().unwrap_or(env);
        head.rsplit('.').next().unwrap_or(head)
    }

    /// B-230: the colour UE3's light pass uses, `pow(LightColor / 255, 2.2) * Brightness` (FLinearColor(FColor) goes
    /// through the sRGB table), when the raw colour is known; else `color`. Decoded from the port's point-light pass:
    /// C1PointLightFX_7 at 81610 has LightColor (47, 34, 23), Brightness 18.53, and the pixel shader's
    /// LightColorAndFalloffExponent (c4) is (0.449, 0.220, 0.093, 5): `color` would be (3.415, 2.471, 1.671).
    /// `color * raw^1.2` is the same thing without needing Brightness on its own.
    pub fn ue3_color(&self) -> [f32; 3] {
        if self.raw == [0.0; 3] {
            return self.color;
        }
        let g = |k: usize| self.color[k] * self.raw[k].max(0.0).powf(1.2);
        [g(0), g(1), g(2)]
    }

    /// B-245: [`Light::ue3_color`] for a light environment's light. An older host sends no raw colour for directional
    /// and SH lights; UE3's DynamicLightEnvironment stores its directional as a colour normalised to a 255 maximum
    /// (every 71515 environment has R = 255) times Brightness, so `color / max(color)` recovers the raw colour.
    pub fn ue3_env_color(&self) -> [f32; 3] {
        if self.raw != [0.0; 3] {
            return self.ue3_color();
        }
        let m = self.color[0].max(self.color[1]).max(self.color[2]);
        if m <= 0.0 {
            return self.color;
        }
        let g = |k: usize| self.color[k] * (self.color[k].max(0.0) / m).powf(1.2);
        [g(0), g(1), g(2)]
    }

    /// B-249: a sky light's upper and lower colours as the port's sky pass gets them, `pow(c / 255, 2.2) * brightness`
    /// (pixel constants c4 and c5 at 21115 and 32225: (0.154, 0.215, 0.248) for LightColor (128, 149, 159), Brightness
    /// 0.7, where the plain colour is (0.351, 0.409, 0.436)). Plain colours when the raw ones are unknown.
    pub fn ue3_sky(&self) -> ([f32; 3], [f32; 3]) {
        let dec = |plain: [f32; 3], raw: [f32; 3]| {
            if raw == [0.0; 3] {
                plain
            } else {
                let g = |k: usize| plain[k] * raw[k].max(0.0).powf(1.2);
                [g(0), g(1), g(2)]
            }
        };
        (dec(self.color, self.raw), dec(self.lower, self.raw_lower))
    }

    pub fn luma(&self) -> f32 {
        self.color[0] * 0.3 + self.color[1] * 0.59 + self.color[2] * 0.11
    }
}

/// One dynamic light environment's composite lights.
#[derive(Clone, Debug, Default)]
pub struct LightEnv {
    /// Full `LightEnvironment` component path (the key the feed uses).
    pub path: String,
    pub owner: String,
    pub directional: Option<Light>,
    pub point: Option<Light>,
    pub sh: Option<Light>,
}

/// B-189: a light environment's modulated shadow, as the port draws it (decoded from capture f1938, draws
/// 785-809): UE3's DynamicLightEnvironment puts a zero-brightness point light `LightDistance` (10) bounds radii away
/// in the dominant light direction; it casts a per-object shadow (a perspective depth map of the owner) that
/// multiplies the scene colour by `lerp(m, 1, lit^ModShadowFadeoutExponent)`, where
/// `m = 1 - (1 - ModShadowColor) * fade` and `fade = (1 - max(d * scale + bias, 0)^2)^ShadowFalloffExponent` fades
/// it out between `MinShadowFalloffRadius` and `Radius` from the light.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct EnvShadow {
    /// Light position, Y-up.
    pub pos: [f32; 3],
    pub radius: f32,
    pub color: [f32; 3],
    pub fade_exp: f32,
    pub falloff_exp: f32,
    /// d = distance / radius: `fade` uses `max(d * scale + bias, 0)`.
    pub scale: f32,
    pub bias: f32,
}

impl LightEnv {
    /// Where the environment samples: the point light is placed on the object; fall back to nothing.
    pub fn position(&self) -> Option<[f32; 3]> {
        self.point.as_ref().map(|l| l.pos)
    }

    /// The environment's modulated shadow, if its shadow light casts one.
    pub fn shadow(&self) -> Option<EnvShadow> {
        let p = self.point.as_ref()?;
        if !(p.enabled && p.cast_shadows && p.modulated && p.radius > 0.0) {
            return None;
        }
        // f1938: radius 1352, scale 6.5, bias -5.5 (MinShadowFalloffRadius = 0.846 radius in every feed frame).
        let f = p.min_shadow_falloff_radius.clamp(0.0, p.radius * 0.999);
        let scale = p.radius / (p.radius - f);
        Some(EnvShadow {
            pos: p.pos,
            radius: p.radius,
            color: p.mod_shadow,
            fade_exp: p.mod_fade_exp,
            falloff_exp: p.shadow_falloff_exp,
            scale,
            bias: -f / (p.radius - f),
        })
    }
}

#[derive(Clone, Debug)]
pub struct Fog {
    pub color: [f32; 3],
    /// W4: LightColor alone (0..1, gamma-encoded as authored); the port's fog pass uses LightColor^2.2 and ignores
    /// LightBrightness.
    pub light_color: [f32; 3],
    pub density: f32,
    /// World height (Y-up) the fog is anchored at.
    pub height: f32,
    pub start: f32,
    pub extinction: f32,
}

impl Fog {
    /// `LightBrightness`: the feeds carry `LightColor` and `LightColor x LightBrightness`, so it is their ratio (1 when
    /// the colour is black or the two are not proportional enough to tell).
    pub fn brightness(&self) -> f32 {
        let (mut best, mut k) = (0.0f32, 1.0f32);
        for i in 0..3 {
            if self.light_color[i] > best {
                best = self.light_color[i];
                k = self.color[i] / self.light_color[i];
            }
        }
        if k.is_finite() && k > 0.0 { k } else { 1.0 }
    }

    /// B-392: the colour the port's height-fog pass blends in (its pixel constant c5, in scene units):
    /// `LightColor^2.2 x LightBrightness x log2(e)`. Measured on the port's own passes of three levels (Ambush
    /// brightness 0.4, The Mall 1.40345, MountainCity 2.0): c5 / LightColor^2.2 = 0.5771, 2.0248, 2.8854 = brightness
    /// x 1.4427 to four digits, in every channel. (The earlier model, from a capture where the product happened to be
    /// near 1, took `LightColor^2.2` alone and ignored the brightness.) The log2(e) is the engine's: the pass takes
    /// its transmittance with exp2 and the density constant carries the same factor.
    pub fn pass_color(&self) -> [f32; 3] {
        let k = self.brightness() * std::f32::consts::LOG2_E;
        self.light_color.map(|c| c.powf(2.2) * k)
    }
}

#[cfg(test)]
mod fog_tests {
    use super::*;

    fn fog(light: [f32; 3], brightness: f32) -> Fog {
        Fog { color: light.map(|c| c * brightness), light_color: light, density: 0.0, height: 0.0, start: 0.0, extinction: 1e8 }
    }

    /// The pixel constant c5 of the port's fog pass (magnitudes) next to the level's fog component, dumped from the
    /// running game (draw 22022 of Ambush's chapter 11005 and the first pass of each other level).
    #[test]
    fn pass_color_matches_the_ports_constants() {
        let levels = [
            ("Ambush", [125.0 / 255.0, 182.0 / 255.0, 200.0 / 255.0], 0.4, [0.12024, 0.274791, 0.338152]),
            ("The Mall", [247.0 / 255.0, 210.0 / 255.0, 134.0 / 255.0], 1.40345, [1.8877, 1.32093, 0.49162]),
            ("MountainCity", [218.0 / 255.0, 194.0 / 255.0, 158.0 / 255.0], 2.0, [2.04372, 1.58118, 1.00661]),
        ];
        for (name, light, b, c5) in levels {
            let got = fog(light, b).pass_color();
            for i in 0..3 {
                assert!((got[i] - c5[i]).abs() <= c5[i] * 2e-3, "{name} channel {i}: {} vs the port's {}", got[i], c5[i]);
            }
        }
    }

    #[test]
    fn brightness_is_recovered_from_the_two_colours() {
        assert!((fog([0.5, 0.7, 0.8], 0.4).brightness() - 0.4).abs() < 1e-6);
        assert!((fog([0.0, 0.7, 0.0], 2.0).brightness() - 2.0).abs() < 1e-6);
        assert_eq!(fog([0.0, 0.0, 0.0], 3.0).brightness(), 1.0);
    }
}

#[derive(Clone, Debug, Default)]
pub struct Frame {
    /// The level's shadow-casting directional light (the sun), if any.
    pub sun: Option<Light>,
    /// Other level directional lights that affect dynamic objects but aren't the sun (the fill).
    pub fills: Vec<Light>,
    /// Sky lights, summed into a hemisphere ambient.
    pub sky_up: [f32; 3],
    pub sky_down: [f32; 3],
    /// B-249: the same sums with each sky light decoded as UE3 does ([`Light::ue3_sky`]).
    pub sky_up_ue3: [f32; 3],
    pub sky_down_ue3: [f32; 3],
    /// B-328: the skies the port's base pass applies to a dynamic object with no baked light and no light environment:
    /// enabled, `Dynamic` lighting channel on, not volume-limited (see [`Light::reaches_dynamic`]). Sums as
    /// `sky_up` / `sky_up_ue3` are, and how many skies went in.
    pub sky_dyn_up: [f32; 3],
    pub sky_dyn_down: [f32; 3],
    pub sky_dyn_up_ue3: [f32; 3],
    pub sky_dyn_down_ue3: [f32; 3],
    pub sky_dyn_count: u32,
    /// B-345 (#32): skies that light only dynamic objects (`Dynamic` channel on, `Static` off), as the stylized
    /// counter-kill's `SkyLightSpawnable` for its fighters: (up, down) sums plain and UE3-decoded, and how many.
    pub sky_kill_up: [f32; 3],
    pub sky_kill_down: [f32; 3],
    pub sky_kill_up_ue3: [f32; 3],
    pub sky_kill_down_ue3: [f32; 3],
    pub sky_kill_count: u32,
    /// B-328: the sun reaches a lightless dynamic object ([`Light::reaches_dynamic`]); the port draws its directional pass
    /// for such an object (shadowed by a shadow map n1 doesn't have).
    pub sun_dyn: bool,
    /// Level lights that are really dynamic: they light static meshes too.
    pub dynamic: Vec<Light>,
    /// Count of baked level lights skipped (already in lightmaps).
    pub baked_skipped: usize,
    pub envs: Vec<LightEnv>,
    pub fog: Option<Fog>,
    pub post: PostFeed,
    pub camera_pos: Option<[f32; 3]>,
}

impl Frame {
    pub fn from_json(s: &str) -> Result<Frame> {
        let v: Value = serde_json::from_str(s).context("feed frame json")?;
        Frame::from_value(&v)
    }

    pub fn load(path: &std::path::Path) -> Result<Frame> {
        let s = std::fs::read_to_string(path).with_context(|| format!("read {}", path.display()))?;
        Frame::from_json(&s)
    }

    pub fn from_value(v: &Value) -> Result<Frame> {
        let lights: Vec<Light> = v
            .get("lights")
            .and_then(Value::as_array)
            .map(|a| a.as_slice())
            .unwrap_or(&[])
            .iter()
            .filter_map(Light::parse)
            .collect();
        // Fog: the first attached HeightFogComponent.
        let mut fog = None;
        if let Some(h) = v.get("fog").and_then(Value::as_array).and_then(|a| a.iter().find(|x| x.get("class").and_then(Value::as_str) == Some("HeightFogComponent"))) {
            let p = &h["props"];
            if b(p, "bEnabled") {
                let c = col(p, "LightColor");
                let k = f(p, "LightBrightness", 1.0);
                fog = Some(Fog {
                    color: [c[0] * k, c[1] * k, c[2] * k],
                    light_color: c,
                    density: f(p, "Density", 0.0),
                    height: f(p, "Height", 0.0),
                    start: f(p, "StartDistance", 0.0),
                    extinction: f(p, "ExtinctionDistance", 1e8),
                });
            }
        }
        let post = v.get("post").map(PostFeed::from_value).unwrap_or_default();
        let mut fr = Frame::assemble(lights, fog, post);
        if let Some(c) = v.get("camera").and_then(|c| c.get("location")).and_then(Value::as_array) {
            if c.len() == 3 {
                fr.camera_pos = Some(swz([c[0].as_f64().unwrap_or(0.0) as f32, c[1].as_f64().unwrap_or(0.0) as f32, c[2].as_f64().unwrap_or(0.0) as f32]));
            }
        }
        Ok(fr)
    }

    /// Sort parsed lights into the sun, fills, sky, dynamic lights and per-owner environments. Shared by the JSON and
    /// the binary feed.
    pub fn assemble(lights: Vec<Light>, fog: Option<Fog>, post: PostFeed) -> Frame {
        let mut fr = Frame::default();
        let mut envs: BTreeMap<String, LightEnv> = BTreeMap::new();
        let mut level: Vec<Light> = vec![];
        for l in lights {
            if let Some(e) = l.env.clone() {
                let ent = envs.entry(e.clone()).or_insert_with(|| LightEnv { owner: Light::env_owner(&e).to_string(), path: e, ..Default::default() });
                match l.kind {
                    Kind::Directional => ent.directional = Some(l),
                    Kind::Point | Kind::Spot => ent.point = Some(l),
                    Kind::Sh => ent.sh = Some(l),
                    Kind::Sky => {}
                }
            } else {
                level.push(l);
            }
        }
        fr.envs = envs.into_values().collect();
        // The feed marks the sun so the volume tests and shader use the same light.
        // The brightest enabled shadow-casting level directional light is picked for dumps and older feeds.
        let sun_idx = level
            .iter()
            .enumerate()
            .filter(|(_, l)| l.kind == Kind::Directional && l.enabled && l.cast_dynamic_shadows)
            .max_by(|a, b| a.1.selected_sun.cmp(&b.1.selected_sun).then_with(|| a.1.luma().total_cmp(&b.1.luma())))
            .map(|(i, _)| i);
        for (i, l) in level.into_iter().enumerate() {
            match l.kind {
                Kind::Directional if Some(i) == sun_idx => {
                    fr.sun_dyn = l.reaches_dynamic();
                    fr.sun = Some(l)
                }
                Kind::Directional => {
                    if l.enabled {
                        fr.fills.push(l);
                    }
                }
                Kind::Sky => {
                    if l.enabled {
                        for k in 0..3 {
                            fr.sky_up[k] += l.color[k];
                            fr.sky_down[k] += l.lower[k];
                        }
                        let (up, dn) = l.ue3_sky();
                        for k in 0..3 {
                            fr.sky_up_ue3[k] += up[k];
                            fr.sky_down_ue3[k] += dn[k];
                        }
                        if l.affects_dynamic && !l.affects_static {
                            fr.sky_kill_count += 1;
                            for k in 0..3 {
                                fr.sky_kill_up[k] += l.color[k];
                                fr.sky_kill_down[k] += l.lower[k];
                                fr.sky_kill_up_ue3[k] += up[k];
                                fr.sky_kill_down_ue3[k] += dn[k];
                            }
                        }
                        if l.reaches_dynamic() {
                            fr.sky_dyn_count += 1;
                            for k in 0..3 {
                                fr.sky_dyn_up[k] += l.color[k];
                                fr.sky_dyn_down[k] += l.lower[k];
                                fr.sky_dyn_up_ue3[k] += up[k];
                                fr.sky_dyn_down_ue3[k] += dn[k];
                            }
                        }
                    }
                }
                Kind::Sh => {}
                Kind::Point | Kind::Spot => {
                    if l.baked {
                        fr.baked_skipped += 1;
                    } else if l.enabled && l.luma() > 1e-4 && l.radius > 0.0 {
                        fr.dynamic.push(l);
                    }
                }
            }
        }
        fr.fog = fog;
        fr.post = post;
        fr
    }

    /// Index of the light environment whose point light is nearest `p` (Y-up), within `max_dist`.
    pub fn nearest_env(&self, p: [f32; 3], max_dist: f32) -> Option<usize> {
        let mut best: Option<(usize, f32)> = None;
        for (i, e) in self.envs.iter().enumerate() {
            let Some(q) = e.position() else { continue };
            let d = ((q[0] - p[0]).powi(2) + (q[1] - p[1]).powi(2) + (q[2] - p[2]).powi(2)).sqrt();
            if d <= max_dist && best.is_none_or(|(_, bd)| d < bd) {
                best = Some((i, d));
            }
        }
        best.map(|x| x.0)
    }
}

/// UE3 point-light distance attenuation: `pow(saturate(1 - (d/radius)^2), FalloffExponent)`. A zero exponent means
/// UE3's inverse-square-style curve; here a smooth `(1 - x)^2` window so it still reaches zero at the radius.
pub fn point_attenuation(dist: f32, radius: f32, falloff: f32) -> f32 {
    let x = (dist / radius.max(1e-3)).powi(2);
    let w = (1.0 - x).clamp(0.0, 1.0);
    if falloff <= 0.0 { w * w } else { w.powf(falloff) }
}

/// Spot cone attenuation: `saturate((cos - cos_outer) / (cos_inner - cos_outer))` squared.
pub fn spot_attenuation(cos_angle: f32, inner_deg: f32, outer_deg: f32) -> f32 {
    let co = outer_deg.to_radians().cos();
    let ci = inner_deg.to_radians().cos().max(co + 1e-4);
    let t = ((cos_angle - co) / (ci - co)).clamp(0.0, 1.0);
    t * t
}

/// UE3's `FSHVector::SHBasisFunction` for a unit vector in UE3 axes.
pub fn sh_basis(v: [f32; 3]) -> [f32; 9] {
    let (x, y, z) = (v[0], v[1], v[2]);
    [
        0.282095,
        -0.488603 * y,
        0.488603 * z,
        -0.488603 * x,
        1.092548 * x * y,
        -1.092548 * y * z,
        0.315392 * (3.0 * z * z - 1.0),
        -1.092548 * x * z,
        0.546274 * (x * x - y * y),
    ]
}

/// Diffuse irradiance of an SH light for a surface normal given in UE3 axes: the incident-radiance SH weighted by the
/// cosine lobe (pi, 2pi/3, pi/4 per band), not divided by pi (UE3 does not), clamped at zero.
pub fn sh_diffuse(sh: &[[f32; 9]; 3], n_ue: [f32; 3]) -> [f32; 3] {
    let b = sh_basis(n_ue);
    // UE3 Lambert diffuse transfer (pi, 2pi/3, pi/4), as the port's SH light pass uses (W4).
    let p = std::f32::consts::PI;
    let w = [p, 2.0 * p / 3.0, 2.0 * p / 3.0, 2.0 * p / 3.0, p / 4.0, p / 4.0, p / 4.0, p / 4.0, p / 4.0];
    let mut o = [0.0; 3];
    for c in 0..3 {
        let mut s = 0.0;
        for i in 0..9 {
            s += sh[c][i] * b[i] * w[i];
        }
        o[c] = s.max(0.0);
    }
    o
}

/// B-328: the irradiance the port's base pass gives a dynamic object with no baked light and no light environment, from
/// the lights that reach it ([`Light::reaches_dynamic`]): the skies weighted by the squared half-Lambert of the normal
/// against up (`n_up`, the normal's component along up), plus the sun's `N.L` diffuse when it reaches the object. The
/// WGSL in `matdef/src/scene.wgsl` computes the same. The sun's shadow map is not modelled.
pub fn lightless_irradiance(n_up: f32, sky_up: [f32; 3], sky_down: [f32; 3], sun: Option<([f32; 3], f32)>) -> [f32; 3] {
    let wu = 0.5 + 0.5 * n_up;
    let wd = 0.5 - 0.5 * n_up;
    let mut out = [0.0; 3];
    for k in 0..3 {
        out[k] = wu * wu * sky_up[k] + wd * wd * sky_down[k];
        if let Some((col, n_dot_l)) = sun {
            out[k] += col[k] * n_dot_l.max(0.0);
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn p3(n: &str) -> Option<Frame> {
        // Captured scene-feed frames (not in the repo): FEED_DIR names their directory; without it the tests skip.
        let p = std::env::var("FEED_DIR").ok()?;
        Frame::load(&std::path::Path::new(&p).join(n)).ok()
    }

    #[test]
    fn attenuation_curve() {
        assert!((point_attenuation(0.0, 1000.0, 2.0) - 1.0).abs() < 1e-6);
        assert_eq!(point_attenuation(1000.0, 1000.0, 2.0), 0.0);
        assert!((point_attenuation(500.0, 1000.0, 2.0) - 0.5625).abs() < 1e-5);
        assert!(spot_attenuation(1.0, 20.0, 44.0) > 0.99);
        assert_eq!(spot_attenuation(0.0, 20.0, 44.0), 0.0);
    }

    #[test]
    fn ue3_light_colour_is_srgb_decoded() {
        // B-230: C1PointLightFX_7 at 81610, LightColor (47, 34, 23), Brightness 18.5302; the port's light pass had
        // LightColorAndFalloffExponent (0.44886, 0.22016, 0.09317, 5).
        let json = r#"{"lights":[{"class":"PointLightComponent","props":{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 10135.2,345.5,360.7,1],"Brightness":18.5302,"LightColor":[47,34,23,0],"bEnabled":true,"Radius":1246.3,"FalloffExponent":5,"LightingChannels":{"Static":true,"Dynamic":true}}}]}"#;
        let fr = Frame::from_json(json).unwrap();
        let l = &fr.dynamic[0];
        let c = l.ue3_color();
        for (a, b) in c.iter().zip([0.44886, 0.22016, 0.09317]) {
            assert!((a - b).abs() < 0.002, "{c:?}");
        }
        assert!((l.color[0] - 3.4155).abs() < 1e-3);
        let packed = pack::DynFrame::from_frame(&fr, pack::MAX_LIGHTS, false).lights[0];
        assert!((packed[4] - 0.44886).abs() < 0.002 && packed[7] == 5.0);
        let plain = pack::DynFrame::from_frame_with(&fr, pack::MAX_LIGHTS, false, false).lights[0];
        assert!((plain[4] - 3.4155).abs() < 1e-3);
    }

    #[test]
    fn sun_and_sky_colours_are_srgb_decoded() {
        // B-249: the 21115 level (feed frame 2 of run draws1). The port's pixel constants: the sun pass c4 = (4.787, 1.945,
        // 0.680) for LightColor (250, 166, 103), Brightness 5; the sky pass c4 = (0.154, 0.215, 0.248) for LightColor
        // (128, 149, 159), Brightness 0.7, and c5 = (0.030, 0.024, 0.016) for the lower colour (LowerBrightness 0.7).
        let json = r#"{"lights":[{"class":"DirectionalLightComponent","props":{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1],"Brightness":5,"LightColor":[250,166,103,0],"bEnabled":true,"CastDynamicShadows":true,"LightingChannels":{"Static":true,"Dynamic":true}}},
            {"class":"SkyLightComponent","props":{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 5,6,7,1],"Brightness":0.7,"LightColor":[128,149,159,0],"LowerBrightness":0.7,"LowerColor":[60,56,48,0],"bEnabled":true}}]}"#;
        let fr = Frame::from_json(json).unwrap();
        let near = |c: &[f32], want: [f32; 3]| c.iter().zip(want).all(|(a, b)| (a - b).abs() < 0.003);
        let sun = fr.sun.as_ref().unwrap();
        assert!(near(&sun.ue3_color(), [4.787, 1.945, 0.680]), "{:?}", sun.ue3_color());
        assert!(near(&sun.color, [4.902, 3.255, 2.020]));
        assert!(near(&fr.sky_up_ue3, [0.154, 0.215, 0.248]), "{:?}", fr.sky_up_ue3);
        assert!(near(&fr.sky_up, [0.351, 0.409, 0.436]));
        let low = (|c: f32| (c / 255.0).powf(2.2) * 0.7);
        assert!(near(&fr.sky_down_ue3, [low(60.0), low(56.0), low(48.0)]), "{:?}", fr.sky_down_ue3);
        // A host without the raw colours (zeros) keeps the plain sums.
        let mut l = Light::parse(&serde_json::from_str::<Value>(r#"{"class":"SkyLightComponent","props":{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1],"Brightness":0.7,"LightColor":[128,149,159,0],"bEnabled":true}}"#).unwrap()).unwrap();
        l.raw = [0.0; 3];
        assert_eq!(l.ue3_sky().0, l.color);
    }

    #[test]
    fn kill_lights_are_the_dynamic_only_ones() {
        // B-345 (#32): the stylized counter-kill spawns spot lights and a sky light on the `Dynamic` channel only, for
        // its fighters. They are packed only when asked (`dynamic_only`), and the dynamic-only sky is summed apart.
        let spot = |x: f32, st: bool| {
            format!(
                r#"{{"class":"SpotLightComponent","props":{{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, {x},0,0,1],"Brightness":5,"LightColor":[255,255,255,0],"bEnabled":true,"Radius":1000,"LightingChannels":{{"Static":{st},"Dynamic":true}}}}}}"#
            )
        };
        let sky = r#"{"class":"SkyLightComponent","props":{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1],"Brightness":3,"LightColor":[255,255,255,0],"bEnabled":true,"LightingChannels":{"Static":false,"Dynamic":true}}}"#;
        let fr = Frame::from_json(&format!(r#"{{"lights":[{},{},{}]}}"#, spot(0.0, true), spot(100.0, false), sky)).unwrap();
        assert_eq!(fr.dynamic.len(), 2);
        assert_eq!(pack::DynFrame::from_frame_env(&fr, 64, false, true, false).lights.len(), 1);
        let k = pack::DynFrame::from_frame_opts(&fr, 64, false, true, false, Some(0.5));
        assert_eq!(k.lights.len(), 2);
        assert!((k.lights[1][4] - 0.5 * k.lights[0][4]).abs() < 1e-5, "{:?}", k.lights);
        assert_eq!(pack::DynFrame::from_frame_opts(&fr, 64, false, true, false, Some(0.0)).lights.len(), 1);
        assert_eq!(fr.sky_kill_count, 1);
        assert!((fr.sky_kill_up[0] - 3.0).abs() < 1e-4, "{:?}", fr.sky_kill_up);
        assert!(fr.sky_kill_up_ue3[0] > 0.0);
    }

    #[test]
    fn dynamic_sky_is_the_lights_that_reach_every_dynamic_object() {
        // B-328: a chapter's five skies and what the port's base pass for a door with no baked light and no light
        // environment summed: up (0.2062, 0.1675, 0.0646), down (0.0433, 0.0465, 0.0276). Two skies have the `Dynamic`
        // channel off, one is limited to its light volumes (`bUseVolumes`); the other two are the port's sum.
        let sky = |c: [u8; 3], b: f32, lc: [u8; 3], lb: f32, dynamic: bool, vol: bool| {
            format!(
                r#"{{"class":"SkyLightComponent","props":{{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1],"Brightness":{b},"LightColor":[{},{},{},0],"LowerBrightness":{lb},"LowerColor":[{},{},{},0],"bEnabled":true,"bUseVolumes":{vol},"LightingChannels":{{"Static":true,"Dynamic":{dynamic}}}}}}}"#,
                c[0], c[1], c[2], lc[0], lc[1], lc[2]
            )
        };
        let lights = [
            sky([179, 152, 117], 0.43, [146, 173, 166], 0.19, true, true),
            sky([97, 79, 54], 0.5, [220, 156, 99], 0.04, true, false),
            sky([146, 138, 88], 0.5, [79, 115, 97], 0.19, true, false),
            sky([255, 255, 255], 0.5, [255, 255, 255], 0.0, false, false),
            sky([219, 171, 136], 0.6, [181, 182, 210], 0.12, false, false),
        ];
        let fr = Frame::from_json(&format!(r#"{{"lights":[{}]}}"#, lights.join(","))).unwrap();
        let near = |c: &[f32], want: [f32; 3]| c.iter().zip(want).all(|(a, b)| (a - b).abs() < 0.002);
        assert_eq!(fr.sky_dyn_count, 2);
        assert!(!fr.sun_dyn, "no sun in this feed");
        assert!(near(&fr.sky_dyn_up_ue3, [0.2062, 0.1675, 0.0646]), "{:?}", fr.sky_dyn_up_ue3);
        assert!(near(&fr.sky_dyn_down_ue3, [0.0433, 0.0465, 0.0276]), "{:?}", fr.sky_dyn_down_ue3);
        // The all-skies sum the hemisphere uses stays as it was (a lot brighter).
        assert!(fr.sky_up_ue3[0] > 0.4, "{:?}", fr.sky_up_ue3);
        // A host that doesn't carry `bUseVolumes` counts the volume-limited sky in.
        let old = lights.join(",").replace(r#""bUseVolumes":true,"#, "");
        assert_eq!(Frame::from_json(&format!(r#"{{"lights":[{old}]}}"#)).unwrap().sky_dyn_count, 3);
    }

    #[test]
    fn lightless_irradiance_is_squared_half_lambert_skies_plus_the_sun() {
        let (up, dn) = ([0.2062, 0.1675, 0.0646], [0.0433, 0.0465, 0.0276]);
        // Facing up: the up colour alone; facing down: the down colour alone; sideways: a quarter of each.
        assert_eq!(lightless_irradiance(1.0, up, dn, None), up);
        assert_eq!(lightless_irradiance(-1.0, up, dn, None), dn);
        let side = lightless_irradiance(0.0, up, dn, None);
        assert!((side[0] - 0.25 * (up[0] + dn[0])).abs() < 1e-6);
        // The sun adds colour * N.L, nothing when the surface faces away.
        let sun = ([4.87, 2.83, 1.23], 0.5);
        let lit = lightless_irradiance(0.0, up, dn, Some(sun));
        assert!((lit[0] - side[0] - 2.435).abs() < 1e-4);
        assert_eq!(lightless_irradiance(0.0, up, dn, Some((sun.0, -0.3))), side);
    }

    #[test]
    fn sun_reaches_dynamic_objects_by_its_channel_and_volume_flag() {
        // B-328: chapter 72545's sun (Static + Dynamic channels, bUseVolumes off) gets the port's directional pass on a
        // lightless object; its exclusion volumes are ignored because bUseVolumes is off.
        let sun = |dynamic: bool, vol: bool| {
            format!(
                r#"{{"lights":[{{"class":"DirectionalLightComponent","props":{{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1],"Brightness":5,"LightColor":[252,197,135,0],"bEnabled":true,"CastDynamicShadows":true,"bUseVolumes":{vol},"LightingChannels":{{"Static":true,"Dynamic":{dynamic}}}}}}}]}}"#
            )
        };
        assert!(Frame::from_json(&sun(true, false)).unwrap().sun_dyn);
        assert!(!Frame::from_json(&sun(false, false)).unwrap().sun_dyn);
        assert!(!Frame::from_json(&sun(true, true)).unwrap().sun_dyn);
    }

    #[test]
    fn env_light_colour_is_srgb_decoded() {
        // B-245: 50 Cent's light environment at 71515 (feed frame 1 of run d1), directional LightColor (255, 202, 143),
        // Brightness 5.362; the port's directional pass (PS 8a36feff) had c5 = (5.362, 3.2116, 1.502).
        let json = r#"{"lights":[{"class":"DirectionalLightComponent","props":{"LightToWorld":[1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1],"Brightness":5.362,"LightColor":[255,202,143,66],"bEnabled":true,"LightEnvironment":"L.Ch_Type1_50Cent_2.DynamicLightEnvironmentComponent_106","LightingChannels":{"Static":true,"Dynamic":true}}},
            {"class":"SphericalHarmonicLightComponent","props":{"LightToWorld":[0,0,1,0, 0,1,0,0, 1,0,0,0, 0,0,0,1],"Brightness":1,"LightColor":[255,255,255,0],"bEnabled":true,"LightEnvironment":"L.Ch_Type1_50Cent_2.DynamicLightEnvironmentComponent_106","WorldSpaceIncidentLighting":{"R":{"V":[0.6511,0,0,0,0,0,0,0,0]},"G":{"V":[0.5459,0,0,0,0,0,0,0,0]},"B":{"V":[0.3833,0,0,0,0,0,0,0,0]}}}}]}"#;
        let fr = Frame::from_json(json).unwrap();
        let e = &fr.envs[0];
        let port = [5.362, 3.2116, 1.502];
        let near = |c: &[f32], want: [f32; 3]| c.iter().zip(want).all(|(a, b)| (a - b).abs() < 0.003);
        let on = pack::pack_env_with(e, true);
        assert!(near(&on[4..7], port), "{:?}", &on[4..7]);
        let off = pack::pack_env(e);
        assert!(near(&off[4..7], [5.362, 4.2476, 3.0069]), "{:?}", &off[4..7]);
        // The SH light is white: its coefficients pass through either way (the port's c7 is the DC term as fed).
        assert!(near(&on[16..19], [0.6511, 0.5459, 0.3833]));
        // An older host sends no raw colour: the 255-normalised colour recovers it.
        let mut d = e.directional.clone().unwrap();
        d.raw = [0.0; 3];
        assert!(near(&d.ue3_env_color(), port), "{:?}", d.ue3_env_color());
        let on_fr = pack::DynFrame::from_frame_env(&fr, 0, true, true, true);
        assert!(near(&on_fr.envs[0][4..7], port));
    }

    #[test]
    fn sh_dc_only_is_flat() {
        let mut sh = [[0.0; 9]; 3];
        sh[0][0] = 1.0;
        let a = sh_diffuse(&sh, [0.0, 0.0, 1.0]);
        let b = sh_diffuse(&sh, [1.0, 0.0, 0.0]);
        assert!((a[0] - b[0]).abs() < 1e-6 && (a[0] - 0.886227).abs() < 1e-5);
    }

    #[test]
    fn env_shadow_matches_port() {
        // A light environment's shadow light as the feed carries it; f1938's projection pass (draw 792) used
        // radius 1352 and fade scale/bias 6.5/-5.5, i.e. MinShadowFalloffRadius = 11/13 of the radius.
        let v: Value = serde_json::from_str(r#"{"class": "PointLightComponent", "name": "p", "props": {
            "LightToWorld": [1,0,0,0, 0,1,0,0, 0,0,1,0, 3436.02,193.442,1136.1,1], "Radius": 1352.0,
            "Brightness": 0, "LightColor": [255,255,255,0], "bEnabled": true, "CastShadows": true,
            "LightShadowMode": "LightShadow_Modulate", "ModShadowColor": [0.6437, 0.6242, 0.6226, 1],
            "ModShadowFadeoutExponent": 3, "ShadowFalloffExponent": 2, "MinShadowFalloffRadius": 1144.0,
            "LightEnvironment": "X.DynamicLightEnvironmentComponent_1"}}"#).unwrap();
        let l = Light::parse(&v).unwrap();
        let e = LightEnv { point: Some(l), ..Default::default() };
        let s = e.shadow().unwrap();
        assert!((s.scale - 6.5).abs() < 0.01 && (s.bias + 5.5).abs() < 0.01, "{s:?}");
        assert_eq!(s.pos, [3436.02, 1136.1, 193.442]);
        assert_eq!((s.fade_exp, s.falloff_exp), (3.0, 2.0));
        let mut e2 = e.clone();
        e2.point.as_mut().unwrap().modulated = false;
        assert!(e2.shadow().is_none());
    }

    #[test]
    fn recorded_frame() {
        let Some(f) = p3("frame_000006.json") else { return };
        let sun = f.sun.as_ref().expect("sun");
        // Mission 6 sun: brightness 1.5, travels (0.15, -0.85, -0.51) in UE axes -> Y-up (0.15, -0.51, -0.85)
        assert!((sun.color[0] - 252.0 / 255.0 * 1.5).abs() < 1e-3);
        assert!((sun.travel[0] - 0.1512).abs() < 2e-3 && (sun.travel[1] + 0.5078).abs() < 2e-3);
        assert_eq!(f.envs.len(), 35);
        assert!(f.envs.iter().all(|e| e.directional.is_some() && e.point.is_some() && e.sh.is_some()));
        // only the scripted point light and the disabled movable light are dynamic; the 70-odd level lights are baked
        assert_eq!(f.dynamic.len(), 1, "{:?}", f.dynamic.iter().map(|l| &l.name).collect::<Vec<_>>());
        assert!(f.baked_skipped > 50);
        let fog = f.fog.as_ref().unwrap();
        assert_eq!((fog.height, fog.start), (6443.0, 4000.0));
        assert!(f.post.bloom_enabled && (f.post.bloom_scale - 0.5).abs() < 1e-6 && (f.post.bloom_threshold - 1.5).abs() < 1e-6);
        assert!(f.post.grade_is_identity());
        assert_eq!(f.post.material_effect.as_deref(), Some("GEN_PostProcess.FlyingLevel_MAT01"));
        assert!(f.post.tone.enabled && f.post.tone.max_luminosity == 20.0);
    }
}

#[cfg(test)]
mod summary {
    /// `LIGHTFEED_SUMMARY=<feed json> cargo test -p lightfeed summary -- --ignored --nocapture`
    #[test]
    #[ignore]
    fn summary() {
        let p = std::env::var("LIGHTFEED_SUMMARY").unwrap();
        for p in p.split(',') {
            let v: serde_json::Value = serde_json::from_slice(&std::fs::read(p).unwrap()).unwrap();
            let f = super::Frame::from_value(&v).unwrap();
            let mut g = f.clone(); g.envs.clear(); println!("FULL {:#?}", g);
            println!("{p}\n sun {:?}\n fills {} sky_up {:?} sky_down {:?} dynamic {} baked {} envs {}",
                f.sun.as_ref().map(|s| (s.color, s.travel, s.enabled)), f.fills.len(), f.sky_up, f.sky_down, f.dynamic.len(), f.baked_skipped, f.envs.len());
            for e in f.envs.iter().filter(|e| e.path.contains("50Cent")) {
                println!(" packed {:?}", crate::pack::pack_env(e));
                println!(" 50cent dir {:?} sh0 {:?}", e.directional.as_ref().map(|d| (d.color, d.travel)), e.sh.as_ref().map(|s| [s.sh.unwrap()[0][0], s.sh.unwrap()[1][0]]));
            }
        }
    }
}
