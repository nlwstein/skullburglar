// Hybrid renderer research spike: state shared between the game's hooks (src/hybrid.cpp) and the native renderer
// plugin (src/gfx/), which has no access to the game's symbols.
//
// The game owns the one instance and publishes its address in the process environment (BOTS_HYBRID_STATE, hex)
// during static initialization, before any plugin loads (as prompt_state.h does).
//
// Per frame: the game thread writes the frame's camera (from UE3's FSceneView) into cameras[seq % kCameras] and
// bumps `published`. When the 3D scene is suppressed, the guest render thread writes a marker into the GPU command
// stream at the point the scene would have been drawn: a type-0 write of `seq` to register kMarkerRegister. The
// native command processor sees it in stream order and has the renderer draw the host scene for that camera into the
// back buffer before the HUD's draws, which follow in the same stream.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace bots {

// BOTS_N1_VIEWLOG=1: per-view trace of the New renderer's split-screen draw (hybrid.cpp: the camera per view family;
// scene_feed.cpp: the scene walk; hybrid_fill.cpp: each n1 draw). Off by default. N1ViewLogGate(key, sig) is true when
// the signature changed since the last call with that key, or after a second: the trace stays readable at 100+ calls
// a second. Thread-safe, 16 keys.
inline bool N1ViewLogOn() {
  static const bool on = [] {
    const char* v = std::getenv("BOTS_N1_VIEWLOG");
    return v && v[0] != '0';
  }();
  return on;
}
inline bool N1ViewLogAll() {  // BOTS_N1_VIEWLOG=2: no rate limit (a few seconds of every call)
  static const bool on = [] {
    const char* v = std::getenv("BOTS_N1_VIEWLOG");
    return v && v[0] == '2';
  }();
  return on;
}
inline bool N1ViewLogGate(uint64_t key, uint64_t sig) {
  if (N1ViewLogAll()) return true;
  struct Slot {
    uint64_t key = ~0ull, sig = 0;
    int64_t at = 0;
  };
  static std::mutex m;
  static Slot slots[16];
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  std::lock_guard lock(m);
  Slot* s = nullptr;
  for (Slot& c : slots)
    if (c.key == key) s = &c;
  if (!s)
    for (Slot& c : slots)
      if (c.key == ~0ull) { s = &c; s->key = key; s->at = -100000; break; }
  if (!s) return true;
  if (s->sig == sig && now - s->at < 1000) return false;
  s->sig = sig, s->at = now;
  return true;
}

// UE3's camera for one frame, as the scene renderer would have used it. Matrices are UE3 FMatrix as stored: 16 floats,
// row-major, row vectors (v' = v * M, translation in row 3); world space is UE3's (left-handed, Z up, cm).
struct HybridCamera {
  float view[16];
  float proj[16];
  float view_proj[16];
  float inv_view_proj[16];
  float location[3];      // view origin (world)
  float fov;              // horizontal, degrees (from the projection)
  int32_t rotation[3];    // pitch, yaw, roll in UE3 units (65536 = 360 degrees), from the view matrix
  float rect[4];          // view X, Y, SizeX, SizeY in back-buffer pixels
  float time;             // ViewFamily CurrentWorldTime
  uint32_t seq;
  // B-240: the view's screen fade (camera / cinematic fades), as the port's composite applies it: out =
  // pow(saturate(c * fade_scale), 1 / 2.2) + fade_overlay. From FSceneView OverlayColor (+0xE0) and ColorScale (+0xF0):
  // scale = ColorScale.rgb * (1 - Overlay.a), overlay = Overlay.rgb * Overlay.a. fade_amount = Overlay.a.
  float fade_scale[3] = {1, 1, 1};
  float fade_overlay[3] = {0, 0, 0};
  float fade_amount = 0;
  float real_time = 0;    // ViewFamily CurrentRealTime, the clock used by retail motion blur
  uint32_t view_state = 0, scene = 0;
  std::array<float, 4> motion_blur{};  // amount, max velocity, rotation and translation thresholds
  bool motion_stretch = false;
  // B-446: the game's display gamma (its Brightness slider, 1.2 to 3.2, default 2.2). n1_set_display_gamma checks it.
  float display_gamma = 2.2f;
  float god_exposure = 0;
  float god_screen[2] = {};  // light point in texture space for this view
  // Split-screen: the view family holds one FSceneView per local player, and this camera is the first one's. `views` is
  // how many the family has (1 for a single view); the others' cameras are in HybridState::cameras_extra[seq % kCameras]
  // (same seq), so the renderer can draw every view of the marker's family (BOTS_N1_VIEWS=0: the first view only).
  uint32_t views = 1;
};

// Fill 4 (n1, hybrid_fill.cpp): the static meshes UE3 has attached to its scene, read from the live engine objects
// on the game thread (scene_feed.cpp) and drawn by an external renderer library. Assets are named by UE3 path; the
// strings are interned by the game and never freed, so the renderer may key its caches on the pointers.
// B-188: the lighting feed as fixed-layout binary records (no JSON). The layouts are the same as lightfeed::bin in the
// renderer and N1Feed* in n1ffi.h (sizes asserted on both sides); the game fills them straight from guest memory.
inline constexpr uint32_t kHybridNone = 0xFFFFFFFFu;
struct HybridLight {  // 104 bytes
  uint32_t kind;      // 0 point, 1 spot, 2 directional, 3 spherical harmonic, 4 sky
  uint32_t flags;     // 1 enabled, 2 baked, 4 casts dynamic shadows, 8 lights static, 16 lights dynamic,
                      // 32 CastShadows, 64 LightShadowMode == LightShadow_Modulate, 128 sky light: raw LightColor / 255 in
                      // pos and raw LowerColor / 255 in axis (B-249), 256 uses light volumes, 512 selected sun
  uint32_t env;       // index in HybridLighting::paths (the owner's DynamicLightEnvironmentComponent) or kHybridNone
  float radius, falloff, inner_deg, outer_deg;
  float pos[3];       // LightToWorld translation (UE3 axes)
  float axis[3];      // LightToWorld Z row
  float color[3];     // LightColor / 255 * Brightness
  float lower[3];     // LowerColor / 255 * LowerBrightness; point and spot lights: raw LightColor / 255 (B-230)
  int32_t sh;         // index of its 27 floats (R, G, B x 9) in HybridLighting::sh, or -1
  float mod_shadow[3];  // ModShadowColor R, G, B (linear; 1 when absent)
  float mod_fade_exp, shadow_falloff_exp, min_shadow_falloff_radius;  // defaults 3, 2, 0
};
struct HybridFog {  // 44 bytes
  uint32_t present;
  float color[3];
  float light_color[3];  // raw LightColor / 255, no brightness
  float density, height, start, extinction;
};
struct HybridPost {  // 180 bytes; NaN = property absent
  uint32_t present, flags, material_effect;
  float uber_bloom_scale, uber_bloom_threshold, ls_bloom_scale, ls_bloom_threshold;
  float balance[9];
  float desaturation, shadows[3], midtones[3], highlights[3];
  float tone_min, tone_max, tone_scale;
  float god[9];
  float uber_dof[7];  // BloomKernelSize, BlurKernelSize, FalloffExponent, MaxNear/FarBlurAmount, FocusInnerRadius, FocusDistance
};
static_assert(sizeof(HybridLight) == 104 && sizeof(HybridFog) == 44 && sizeof(HybridPost) == 180);
// B-266: a scalar parameter of a post-chain MaterialEffect material, read live (the game drives them: Gangsta Fire's
// PARAMAmount, the low-health fade, the death effect's StartTime). `material` indexes HybridLighting::post_materials,
// `name` is interned. The outermost MaterialInstanceConstant's value wins.
struct HybridPostParam {
  uint32_t material;
  const char* name;
  float value;
  bool operator==(const HybridPostParam&) const = default;
};
struct HybridLighting {
  bool has_fog_post = false;  // this update carries fog and post (sent only when they change)
  std::vector<HybridLight> lights;
  std::vector<std::array<uint32_t, 4>> light_guids;  // one LightGuid per light, including env lights
  std::vector<uint32_t> light_channels;
  std::vector<float> sh;
  std::vector<const char*> paths;  // interned, stable
  HybridFog fog = {};
  std::vector<float> fogvols;  // B-310: 12 floats per fog volume, sent with the fog (see n1_set_fog_volumes)
  HybridPost post = {};
  // The post chain's shown MaterialEffect materials in chain order (interned), not in `paths`. The level's grade is
  // usually the first; inserted chains (fire damage, scenario modes) add theirs (B-227).
  std::vector<const char*> post_materials;
  std::vector<HybridPostParam> post_params;  // B-266, empty with BOTS_N1_POST_MATS=0
  void Clear() {
    has_fog_post = false;
    lights.clear();
    light_guids.clear();
    light_channels.clear();
    sh.clear();
    paths.clear();
  }
};

struct HybridUnmaskedLight {
  uint32_t receiver;  // FPrimitiveSceneInfo, the lifetime of this scene attachment
  std::array<uint32_t, 4> guid;
  bool operator==(const HybridUnmaskedLight&) const = default;
};

struct HybridScene {
  struct Instance {
    float transform[16];  // LocalToWorld, UE3 FMatrix as stored
    const char* mesh;     // StaticMesh path
    const char* light;    // the component's path (its baked vertex light), or null
    uint32_t mat_offset, mat_count;  // range in `materials` (Materials overrides; null entries keep the mesh's)
    const char* env;      // the owner's DynamicLightEnvironmentComponent path (LightEnvironment), or null
    uint32_t scene_info = 0;
    uint32_t casts_dynamic_shadow = 1;
    uint32_t light_channels = ~0u;
    float sky[2][3]{};    // SceneInfo's upper and lower sky colors
    uint32_t sun_excluded = 0;  // light volumes or the mesh's cooked IrrelevantLights exclude the sun
    uint32_t occluder = 0;
    float motion_blur_scale = 1;
  };
  struct Skel {
    float transform[16];  // LocalToWorld
    const char* mesh;     // SkeletalMesh path
    uint32_t bone_offset, bone_count;  // range in `bones`, 16 floats each (SpaceBases, component space)
    uint32_t mat_offset, mat_count;    // range in `materials`
    float bounds[4];                   // world bounding sphere: centre, radius
    const char* env;                   // DynamicLightEnvironmentComponent path, or null
    uint32_t lod = 0;                  // PredictedLODLevel: SpaceBases holds only this LOD's RequiredBones (B-265)
    uint32_t scene_info = 0;
    float sky[2][3]{};                 // SceneInfo's upper and lower sky colors
    float motion_blur_scale = 1;
    static constexpr uint32_t kGodOccluder = 1u << 1;
    static constexpr uint32_t kCastsDynamicShadow = 1u << 2;
    uint32_t flags = kCastsDynamicShadow;  // bots::outline::kSkelOutline: bSpecialHighlight (B-277e)
  };
  // One particle emitter instance (sprite or mesh) with its live particles in `particle_rows`: `count` rows of
  // `row_floats` floats from `row_offset`, each [location 3, old_location 3, size 3, rotation, colour 4,
  // relative_time, payload...] in UE3 units (guest values; local-space rows are moved to world space by the
  // renderer with `transform`). No JSON: the rows are copied straight from guest memory.
  struct Emitter {
    uint32_t kind;  // 0 sprite, 1 mesh
    uint32_t align, sub_h, sub_v, sub_method, local_space;  // EParticleScreenAlignment, sub-image grid, interpolation
    uint32_t lock_axis;    // EParticleAxisLock of an enabled OrientationAxisLock module, 0 (EPAL_NONE) without one
    const char* material;  // the material the emitter draws with
    const char* mesh;      // mesh emitters: StaticMesh path
    uint32_t count, row_offset, row_floats;
    float origin[3];       // emitter location (UE3), for far-to-near ordering
    float transform[16];   // the component's LocalToWorld
    float sort_origin[4];  // B-247: the component's Bounds.Origin (UE3), w = 1 when read: UE3's translucency sort key
  };
  // One SpeedTree placement (B-187): the component's LocalToWorld (scale and translation; the actor's rotation is
  // kept separately), the component's path (its baked vertex light), the tree asset's path and the rotation in UE3
  // units (pitch, yaw, roll).
  struct Tree {
    float transform[16];
    const char* component;
    const char* asset;
    int32_t rotation[3];
  };
  // B-228: an attached DecalComponent (static DecalActors and the DecalManager pools' run-time splats). UE3 never gives
  // a decal a SceneInfo: it draws as pieces of the primitives it lands on (DecalReceivers), which `receivers` names by
  // their index in `instances` (receivers not drawn this frame are left out). Vectors and planes are as the component
  // holds them (Planes: X, Y, Z, W; inside when dot(xyz, p) <= W).
  struct Decal {
    const char* material;  // DecalMaterial path (run-time parameters encoded as for `materials`)
    uint32_t id;           // the component's address
    uint32_t receiver_offset, receiver_count;  // range in `decal_receivers`
    float planes[24];
    float location[3], tangent[3], binormal[3], normal[3];  // HitLocation, HitTangent, HitBinormal, HitNormal
    float width, height, tile[2], offset[2], backface_angle;
    uint32_t flags;  // 1: bProjectOnBackfaces
  };
  std::vector<Decal> decals;
  std::vector<uint32_t> decal_receivers;
  std::vector<Tree> trees;
  std::vector<Emitter> emitters;
  std::vector<float> particle_rows;
  float particles_ms = 0;  // game-thread cost of reading them
  uint64_t frame = 0;  // game frames counted by the feed; 0: nothing published yet
  // The newest published camera when the walk ran: the view of the world state the walk read. The marker that draws
  // this scene can be a frame or more older; a camera riding something fast (a helicopter) then sees that thing
  // where it will be, not where it is, so n1 draws the scene with this camera instead.
  uint32_t cam_seq = 0;
  std::vector<Instance> instances;
  std::vector<Skel> skeletal;
  std::vector<float> bones;
  std::vector<const char*> materials;
  // cooked material instances whose live scalar parameters differ from the cooked file (the focus highlight's
  // `Activated`): n1 draws every section that uses `base` with `variant` ("<base>?&s:Name=v").
  struct LiveMaterial {
    const char* base;
    const char* variant;
  };
  std::vector<LiveMaterial> live_materials;
  // The frame's lights, fog and post chain (B-188). `light` is set when the game built a new lighting state that
  // differs from the last one it published (every BOTS_N1_FEED_EVERY frames at most; fog and post only when they
  // changed); the renderer takes it (clears `light_pending`) and the game keeps an unconsumed update across frames.
  // `lighting` is the same data as the scene feed's JSON, built only with BOTS_N1_FEED=json (the pre-B-188 path, kept
  // for A/B measurement) or BOTS_N1_FEED_VERIFY=1 (the renderer checks both against each other).
  bool light_pending = false;
  HybridLighting light;
  std::string lighting;
  float lighting_ms = 0;  // game-thread cost of building the lighting update
  float build_ms = 0;  // game-thread cost of this frame's walk
  uint32_t walked = 0;  // primitives looked at
};

struct HybridState {
  static constexpr uint32_t kCameras = 64;
  // What the renderer does at a marker: 0 nothing (the back buffer keeps whatever it held), 1 clear to a test colour,
  // 2 a world-space test grid drawn with the frame's camera, 3 the grid's lines over the game's scene, 4 the
  // static meshes of `scene` drawn by the external n1 renderer (BOTS_N1_* in hybrid_fill.cpp).
  std::atomic<uint32_t> fill{0};
  // 1 when split-screen co-op forces the pre-1.0 renderer this run (split_renderer.h); set by the game side (hybrid.cpp)
  // because the renderer library can't see the game's co-op settings. Only the "summary: graphics:" line reads it.
  std::atomic<uint32_t> split_forced{0};
  std::atomic<uint32_t> published{0};  // seq of the newest camera
  // B-187: frames the game should draw its own scene for although the port suppresses it (mode 2), so the SpeedTree
  // capture hook sees the trees' draws. The renderer sets it when a tree asset has no geometry cache yet; Render()
  // counts it down, and the n1 marker is emitted in those frames so the capture session advances.
  std::atomic<int> capture_frames{0};
  // B-243: n1 has finished its startup step (every shader and pipeline it can need is built). Until then the game
  // draws its own scene although the port suppresses it (fill 4, not dual), so a cold n1 cache never shows a partial
  // frame. The renderer sets it (hybrid_fill.cpp PumpN1Warmup); BOTS_N1_PORT_UNTIL_READY=0 lets n1 draw from the start.
  // B-279 in-game FPS counter (fps_counter.h): the app sets `fps_counter` when the setting is on, and the renderer
  // then counts every frame it hands to the presenter in `swaps`. Off, the renderer's cost is one relaxed load.
  std::atomic<uint32_t> fps_counter{0};
  std::atomic<uint64_t> swaps{0};
  std::atomic<uint32_t> n1_ready{0};
  std::atomic<uint64_t> markers_seen{0}, fills_drawn{0};  // renderer side, for the log
  HybridCamera cameras[kCameras] = {};
  // The second and later views of the family published as `cameras[seq % kCameras]` (HybridCamera::views).
  static constexpr int kExtraViews = 3;
  HybridCamera cameras_extra[kCameras][kExtraViews] = {};
  // Fill 4: the newest scene. The game swaps its finished frame in, the renderer swaps it out (both under the lock).
  std::mutex scene_mutex;
  std::condition_variable scene_cv;  // notified when the game swaps a new scene in
  HybridScene scene;
  // Published by the guest render thread under scene_mutex, before its scene marker.
  uint64_t unmasked_light_revision = 0;
  std::vector<HybridUnmaskedLight> unmasked_lights;
  // Dual render (BOTS_HYBRID_DUAL=1, parity harness): the game's own scene is drawn as usual, the marker follows it,
  // and n1 draws the same frame (fill 4's feed and the marker's camera) into an offscreen target of the same size.
  // Each bump of dual_shots asks the renderer for one pair of pictures (port, n1) named after dual_tag
  // (console "hybrid dualshot <tag>"); it waits for n1 to finish streaming first (hybrid_fill.cpp).
  std::atomic<uint32_t> dual{0};
  std::atomic<uint32_t> dual_shots{0};
  char dual_tag[96] = {};
  // B-229 single-quad debug (console "hybrid quad <word> <n> [<max distance>]", "hybrid quad off"): both renderers
  // draw only the n sprite particles nearest the camera whose material path contains <word> (no other particles).
  // n1 gets just those rows; the renderer remembers their positions in quad_keep (world, plus the local position for
  // local-space emitters), and the port's own renderer skips every single-stream sprite-particle draw without a vertex
  // at one of them. The port draws a frame's particles before its scene marker, so it filters by the previous frame's
  // pick: hold the world with Pause (parity_tour --freeze pause; SloMo does not stop particle time).
  std::mutex quad_mutex;
  std::string quad_word;
  uint32_t quad_n = 0;
  float quad_max_dist = 0;
  std::atomic<uint32_t> n1_debug_bits{0};  // B-230 debug A/B: n1_set_debug_bits ("hybrid n1debug <bits>")
  // B-242: n1 draws at most an emitter's RequiredModule MaxDrawCount particles (when bUseMaxDrawCount), the first ones
  // in the instance's index order, as UE3's sprite and mesh replay data does. BOTS_N1_MAX_DRAW=0 (or the console's
  // "hybrid maxdraw 0") draws every live particle, as before.
  std::atomic<uint32_t> max_draw{[] {
    const char* v = std::getenv("BOTS_N1_MAX_DRAW");
    return uint32_t(!(v && v[0] == '0'));
  }()};
  std::atomic<uint32_t> n1_variant{0};  // B-236 debug A/B: variant bits for every emitter ("hybrid n1variant <k>")
  uint32_t quad_variant = 0;      // B-236: n1 sprite orientation variant for the kept emitters (0: as is)
  bool quad_emitter = false;      // B-236: n1 draws the picked particles' whole emitters (the port draws those)
  std::vector<float> quad_keep;  // x, y, z per kept position (UE3 units)
  std::atomic<uint32_t> quad_on{0};
  // B-199 level preload: cooked packages (file stems, e.g. "Ambush_P", "AirlockOne") the game opened, in order. The
  // game appends when it opens a .xxx file (a map, a streamed sublevel, a shared package: the open comes before the
  // level is loaded, let alone visible); the renderer takes them and has n1 load what each holds. `opened` counts
  // every package open, `level_opens` the ones a renderer hold may follow (BOTS_N1_PRELOAD_HOLD_S).
  std::mutex package_mutex;
  std::vector<std::string> packages;
  std::atomic<uint32_t> opened{0};
  // B-287: the map package the game is loading or playing (level_stream.cpp sets it when LoadMap asks for the map); the
  // renderer tells n1 at a level start, which loads again what the last visit to that map used.
  std::mutex map_mutex;
  std::string map_name;
  // Builds with no launcher (iOS, tvOS, Android): the game sets this to a function that saves the explicit pick of the
  // pre-1.0 renderer (renderer = "pre1" in bots.toml), and the renderer's start-failure box offers it as a button.
  std::atomic<void (*)()> pick_pre1{nullptr};
  // The "summary: graphics:" line (graphics_summary.h): the renderer plugin hands each new one to the game, which keeps
  // the newest for the diagnostics file (diagnostics.h SetGraphicsSummary).
  std::atomic<void (*)(const char*)> graphics_summary{nullptr};
  // What the new renderer decided for "New renderer: separate shader modules" (split_shaders_choice.h), as the text kept in
  // bots.toml ("on|reason"): the renderer calls it once when it has started, the game saves it for the launcher.
  std::atomic<void (*)(const char*)> n1_split_auto{nullptr};
  // The `vulkan_hdr` setting as the player left it: the game turns it off for the pre-1.0 renderer, and the line reports both.
  std::atomic<bool> hdr_requested{false};
  // The game window's drawable size and whether it is fullscreen (the game keeps them current; the graphics summary line reports
  // them: the renderer itself only knows the size of the picture it makes, not the window it is shown in).
  std::atomic<uint32_t> window_w{0}, window_h{0};
  std::atomic<bool> window_fullscreen{false};
};

// The register the marker writes: unknown to the Xenos register table (no side effects in the SDK's command
// processor) and never written by the D3D runtime.
inline constexpr uint32_t kHybridMarkerRegister = 0x0030;
// B-220: the marker value written just before the game draws its own scene for a tree-capture frame (fill 4, not dual
// render). From there to that frame's scene marker the renderer hands the scene's draws to the tree capture without
// drawing them: n1 draws over that scene at the marker anyway, and drawing it built the level's scene pipelines and
// loaded its textures for frames nobody saw. Scene markers carry a camera seq, which never has this bit.
// BOTS_HYBRID_CAPTURE_SKIP=0 draws the capture frames' scene as before.
inline constexpr uint32_t kHybridCaptureBegin = 0x80000000u;

inline constexpr const char* kHybridStateEnv = "BOTS_HYBRID_STATE";

// The game's instance, or null (another host, e.g. bots-replay). Looked up once.
inline HybridState* FindHybridState() {
  static HybridState* state = [] {
    char value[32] = {};
#ifdef _WIN32
    if (!GetEnvironmentVariableA(kHybridStateEnv, value, sizeof(value))) return static_cast<HybridState*>(nullptr);
#else
    const char* v = std::getenv(kHybridStateEnv);
    if (!v) return static_cast<HybridState*>(nullptr);
    for (size_t i = 0; v[i] && i + 1 < sizeof(value); ++i) value[i] = v[i];
#endif
    return reinterpret_cast<HybridState*>(uintptr_t(std::strtoull(value, nullptr, 16)));
  }();
  return state;
}

}  // namespace bots
