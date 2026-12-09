//! B-418: what the warm-start manifest (`precompile.rs`) must be keyed by, besides the disc and the code.
//!
//! The SPIR-V files (`spv-*/{hash}.spv`) are named by the hash of the final WGSL text, and the driver's pipeline cache
//! validates itself against the SPIR-V, so both already follow any switch that changes shader text. The manifest did
//! not: it lists scene shaders by *material key* and replays their stored SPIR-V without generating any text, so a
//! runtime switch that changes the text of an unchanged material (`BOTS_N1_SKIN_TANGENT=0`, multisampling, ...) was
//! ignored on every boot after the first. Two fingerprints go into the manifest header and its file name:
//!
//! - **text**: a hash of the final WGSL that the real generators (`shaders::scene_source`, the particle
//!   `module_source`) produce for a fixed probe set (a stand-in material under every shader-flag variant, both sample
//!   shading modes, sprite and mesh particles). Anything inside those generators or their templates that changes the
//!   text, switch or not, changes this hash with no list to keep up to date.
//! - **env**: every `BOTS_N1_*` variable that is set, name and value. This covers what the probes can't see: switches
//!   upstream of the generators (the material IR, the codegen, the texture decode) change the material's own body.
//!   Variables that can't change output (logs, dumps, the cache path, thread counts) are left out; a name missing from
//!   that short list only costs one extra enumeration for someone who sets it, never a wrong picture.

use crate::plan::fnv;
use crate::shaders;
use matdef::codegen::Compiled;
use matdef::shader::ShaderFlags;
use scenefmt::particles::matprog;

/// Variables that name a path, a log or a thread count, never a shader.
fn neutral(name: &str) -> bool {
    const SUFFIXES: [&str; 7] = ["_LOG", "_DUMP", "_PROF", "_DIR", "_FILE", "_THREADS", "_MS"];
    name == "BOTS_N1_CACHE" || name == "BOTS_N1_MANIFEST" || name == "BOTS_N1_PIPELINE_CACHE" || SUFFIXES.iter().any(|s| name.ends_with(s))
}

/// Hash of the shader-relevant variables in `vars` (any order).
pub fn env_fingerprint<I: IntoIterator<Item = (String, String)>>(vars: I) -> u64 {
    let mut v: Vec<(String, String)> = vars.into_iter().filter(|(k, _)| k.starts_with("BOTS_N1_") && !neutral(k)).collect();
    v.sort();
    let mut text = String::new();
    for (k, val) in v {
        text.push_str(&k);
        text.push('=');
        text.push_str(&val);
        text.push('\n');
    }
    fnv(text.as_bytes())
}

/// The launcher settings that act like a `BOTS_N1_*` variable, named as that variable (so they reach the fingerprint
/// the same way): the Distortion setting off is `BOTS_N1_DISTORTION=0` plus `BOTS_N1_DEST_COLOR=0`. Settings left on
/// add nothing, so the fingerprint of a default run does not change.
pub fn setting_vars(distortion_on: bool) -> Vec<(String, String)> {
    if distortion_on {
        return Vec::new();
    }
    vec![("BOTS_N1_DISTORTION".to_string(), "0".to_string()), ("BOTS_N1_DEST_COLOR".to_string(), "0".to_string())]
}

/// `env_fingerprint` of this process (`vars_os`: `vars` panics on a variable that isn't valid Unicode) and of the
/// launcher settings above.
pub fn process_env_fingerprint() -> u64 {
    env_fingerprint(
        std::env::vars_os()
            .map(|(k, v)| (k.to_string_lossy().into_owned(), v.to_string_lossy().into_owned()))
            .chain(setting_vars(crate::vkr::distortion::setting_on())),
    )
}

/// Hash of a sequence of generated texts (order and boundaries count).
pub fn texts_fingerprint<I: IntoIterator<Item = String>>(texts: I) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for t in texts {
        h = (h ^ fnv(t.as_bytes())).wrapping_mul(0x0100_0000_01b3).rotate_left(7);
    }
    h
}

fn probe_material(body: &str) -> Compiled {
    Compiled { body: body.to_string(), params: Vec::new(), ntex: 0, key: "probe".to_string(), has_normal: false, unsupported: Vec::new(), soft: false, dest: false, distortion: false }
}

/// The scene probes: a stand-in material (plain, and one that reads the scene depth) under the base flags and each
/// flag changed on its own, with sample shading off and on.
pub fn scene_probe_texts(gen_text: &dyn Fn(&Compiled, ShaderFlags, bool) -> String) -> Vec<String> {
    let base = ShaderFlags::new(false, false, false, 330);
    let flags = [
        base,
        ShaderFlags { masked: true, ..base },
        ShaderFlags { unlit: true, ..base },
        ShaderFlags { translucent: true, ..base },
        ShaderFlags { lm: false, ..base },
        ShaderFlags { nmap: false, ..base },
        ShaderFlags { spec: false, ..base },
        ShaderFlags { fog: false, ..base },
        ShaderFlags { dynl: false, ..base },
        ShaderFlags { lm_pwl: true, ..base },
        ShaderFlags { fog_mode: 1, ..base },
        ShaderFlags { fog_mode: 2, ..base },
    ];
    let plain = probe_material("fn eval_material(fi: FragIn) -> MatOut {\n    var o: MatOut;\n    return o;\n}\n");
    let soft = probe_material("fn eval_material(fi: FragIn) -> MatOut {\n    var o: MatOut;\n    let w = fi.scene_w;\n    return o;\n}\n");
    let dest = Compiled {
        dest: true,
        ..probe_material("fn eval_material(fi: FragIn) -> MatOut {\n    var o: MatOut;\n    o.emissive = fi.dest_color.rgb;\n    return o;\n}\n")
    };
    let mut out = Vec::new();
    out.push(gen_text(&dest, ShaderFlags { translucent: true, ..base }, false));
    for f in flags {
        for ss in [false, true] {
            out.push(gen_text(&plain, f, ss));
        }
    }
    for ss in [false, true] {
        out.push(gen_text(&soft, base, ss));
    }
    let distortion = Compiled {
        distortion: true,
        ..probe_material("fn eval_material(fi: FragIn) -> MatOut { var o: MatOut; o.distortion = vec2<f32>(1.0); return o; }")
    };
    out.push(gen_text(&distortion, ShaderFlags { translucent: true, ..base }, false));
    out
}

/// The particle probes: sprite and mesh modules, with and without the scene-depth and scene-colour reads.
pub fn particle_probe_texts() -> Vec<String> {
    let mut out = Vec::new();
    for mesh in [false, true] {
        for (soft, dest, distortion) in [(false, false, false), (true, false, false), (false, true, false), (false, false, true)] {
            let c = matprog::Compiled {
                blend: matprog::Blend::Translucent,
                two_sided: false,
                clip: 0.0,
                textures: Vec::new(),
                wgsl: "return vec4<f32>(1.0);".to_string(),
                soft,
                dest,
                distortion,
                unknown: Vec::new(),
            };
            out.push(shaders::particle_source(&c, mesh));
        }
    }
    out
}

/// Hash of the final shader text the scene and particle generators make for the probe set, with this process's switches.
pub fn text_fingerprint() -> u64 {
    texts_fingerprint(scene_probe_texts(&|c, f, ss| shaders::scene_source(c, f, ss)).into_iter().chain(particle_probe_texts()))
}

/// The manifest's file name for a header: one file per distinct header, so flipping a switch back finds its old
/// manifest instead of rebuilding it.
pub fn manifest_name(header: &str) -> String {
    format!("manifest-{:016x}.txt", fnv(header.as_bytes()))
}

/// Manifests kept per cache folder (the newest); older ones are deleted when a new one is written.
pub const KEEP_MANIFESTS: usize = 6;

#[cfg(test)]
mod tests {
    use super::*;

    fn vars(v: &[(&str, &str)]) -> Vec<(String, String)> {
        v.iter().map(|(k, x)| (k.to_string(), x.to_string())).collect()
    }

    #[test]
    fn the_distortion_setting_off_keys_like_its_variables() {
        let on = env_fingerprint(vars(&[("BOTS_N1_GPU_PROF", "1")]).into_iter().chain(setting_vars(true)));
        // Default on: nothing is added.
        assert_eq!(on, env_fingerprint(vars(&[])));
        let off = env_fingerprint(setting_vars(false));
        assert_ne!(on, off);
        // Off by the setting and off by the two variables are the same shaders, and keyed the same.
        assert_eq!(off, env_fingerprint(vars(&[("BOTS_N1_DISTORTION", "0"), ("BOTS_N1_DEST_COLOR", "0")])));
    }

    #[test]
    fn changing_the_text_changes_the_key() {
        let a = texts_fingerprint(["fn a() {}".to_string(), "fn b() {}".to_string()]);
        assert_eq!(a, texts_fingerprint(["fn a() {}".to_string(), "fn b() {}".to_string()]));
        assert_ne!(a, texts_fingerprint(["fn a() {}".to_string(), "fn b() { }".to_string()]));
        assert_ne!(a, texts_fingerprint(["fn b() {}".to_string(), "fn a() {}".to_string()]));
        // Boundaries count: moving text between two entries is a different set of shaders.
        assert_ne!(texts_fingerprint(["ab".to_string(), "c".to_string()]), texts_fingerprint(["a".to_string(), "bc".to_string()]));
    }

    #[test]
    fn scene_probes_follow_the_generator() {
        let real = scene_probe_texts(&|c, f, ss| shaders::scene_source(c, f, ss));
        let edited = scene_probe_texts(&|c, f, ss| {
            let mut s = shaders::scene_source(c, f, ss);
            s.push_str("// one changed line in the skinned vertex shader\n");
            s
        });
        assert!(real.len() > 20);
        assert_ne!(texts_fingerprint(real.clone()), texts_fingerprint(edited));
        // The set is deterministic, and the flag variants really differ from each other.
        assert_eq!(real, scene_probe_texts(&|c, f, ss| shaders::scene_source(c, f, ss)));
        assert_ne!(real[0], real[2]);
        assert_ne!(real[0], real[1]);
    }

    #[test]
    fn real_probe_set_is_stable() {
        assert_eq!(text_fingerprint(), text_fingerprint());
        assert!(particle_probe_texts().iter().all(|t| !t.is_empty()));
    }

    #[test]
    fn env_changes_the_key_and_noise_does_not() {
        let base = env_fingerprint(vars(&[("PATH", "/bin")]));
        assert_eq!(base, env_fingerprint(vars(&[("PATH", "/usr/bin"), ("HOME", "/x")])), "other variables don't count");
        let a = env_fingerprint(vars(&[("BOTS_N1_SKIN_TANGENT", "0")]));
        assert_ne!(base, a);
        assert_ne!(a, env_fingerprint(vars(&[("BOTS_N1_SKIN_TANGENT", "1")])));
        assert_eq!(
            env_fingerprint(vars(&[("BOTS_N1_SKIN_TANGENT", "0"), ("BOTS_N1_SOFTALPHA", "0")])),
            env_fingerprint(vars(&[("BOTS_N1_SOFTALPHA", "0"), ("BOTS_N1_SKIN_TANGENT", "0")])),
            "order doesn't matter"
        );
        // Logs, dumps, the cache path and thread counts can't change a picture.
        for n in ["BOTS_N1_COMPILE_LOG", "BOTS_N1_CACHE", "BOTS_N1_GPU_PROF", "BOTS_N1_AB_DIR", "BOTS_N1_COMPILE_THREADS", "BOTS_N1_MANIFEST"] {
            assert_eq!(base, env_fingerprint(vars(&[(n, "1")])), "{n}");
        }
    }

    #[test]
    fn one_manifest_per_header() {
        assert_ne!(manifest_name("v3 a"), manifest_name("v3 b"));
        assert_eq!(manifest_name("v3 a"), manifest_name("v3 a"));
    }
}
