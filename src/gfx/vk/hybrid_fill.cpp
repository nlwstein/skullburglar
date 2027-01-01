// Hybrid renderer research spike, renderer side (src/hybrid.cpp has the game side): stands in for a separate scene
// renderer. When the game's 3D scene is suppressed, the guest render thread writes a marker (hybrid_state.h) into the
// GPU stream where the scene would have been drawn; native.cpp passes it here, and before the next colour draw (the
// HUD's first) the colour target gets a host-drawn "scene" for the frame's camera:
//   fill 1  a flat test colour over the view rectangle
//   fill 2  a sky gradient and a ground grid (UE3 world units: 1 m lines, 10 m axes) cast through the frame's
//           inverse view-projection, so camera motion shows that the camera is the game's
//   fill 3  the grid lines only, over the game's own scene (not suppressed): lines that stay put on the world as the
//           camera moves check the camera against what the game draws
//   fill 4  the n1 renderer (an external library, built with -DBOTS_N1FFI_DIR=<dir with include/n1ffi.h and
//           libn1ffi.a>): the static meshes the game publishes each frame (HybridScene, scene_feed.cpp Live) drawn
//           from disc assets with the frame's camera, recorded into this command buffer. Environment:
//             BOTS_N1_COOKED   the cooked packages (default game/C1Game/CookedXenon)
//             BOTS_N1_CACHE    a writable cache directory (default cache/n1)
//             BOTS_N1_THREADS  asset loader threads (default 2); BOTS_N1_BUDGET uploads per frame (default 8)
//             BOTS_N1_LOG      seconds between stats lines (default 5)
// It records into the frame's command buffer like a format transfer: its own one-attachment rendering, so the game's
// pass simply reopens for the HUD.
#include "../../path_utf8.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__)  // Android's bionic has no malloc_trim
#include <malloc.h>
#endif

#include <rex/logging.h>

#include <glslang/Public/ShaderLang.h>

#include "../../graphics_summary.h"
#include "../../setup/split_shaders_choice.h"
#include "../../hybrid_state.h"
#include "../../instr_state.h"
#include "../image_diff.h"
#include "../start_failure.h"
#include "renderer.h"
#include "dr_shim.h"

#ifdef BOTS_N1FFI
#include <n1ffi.h>
#include "../../aa_math.h"
#endif

namespace bots::gfx::vk {
namespace {

// gl_FragCoord -> NDC in the view rectangle (D3D: +y up) -> two depths through UE3's InvViewProjection (row vectors,
// stored row-major: as a GLSL mat4 it is the transpose, so M * v is UE3's v * M) -> a world ray.
constexpr const char* kFillShader = R"(
layout(push_constant) uniform Fill {
  mat4 inv_view_proj;
  vec4 rect;     // x, y, width, height (host pixels)
  vec4 origin;   // camera location (world), ground height
} fill;
layout(location = 0) out vec4 color;
vec3 Unproject(vec2 ndc, float z) {
  vec4 p = fill.inv_view_proj * vec4(ndc, z, 1.0);
  return p.xyz / p.w;
}
float Lines(vec2 p, float spacing, float width) {
  vec2 g = abs(fract(p / spacing - 0.5) - 0.5) * spacing;
  vec2 w = fwidth(p) * width;
  vec2 l = 1.0 - smoothstep(vec2(0.0), w, g);
  return max(l.x, l.y);
}
void main() {
  vec2 uv = (gl_FragCoord.xy - fill.rect.xy) / fill.rect.zw;
  vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
  vec3 a = Unproject(ndc, 0.0), b = Unproject(ndc, 0.5);
  vec3 dir = normalize(b - a);
  vec3 sky = mix(vec3(0.78, 0.66, 0.50), vec3(0.25, 0.45, 0.75), clamp(dir.z * 2.0, 0.0, 1.0));
  float line = 0.0;
  vec3 ground = sky;
  if (dir.z < -1e-4) {
    float t = (fill.origin.w - a.z) / dir.z;
    vec2 p = a.xy + dir.xy * t;
    float fade = exp(-t / 20000.0);
    float minor = Lines(p, 100.0, 1.0), major = Lines(p, 1000.0, 2.0);
    line = max(minor * 0.5, major) * fade;
    ground = mix(vec3(0.42, 0.36, 0.28), sky, 1.0 - fade);
    // world axes through the origin: X red, Y green
    float ax = 1.0 - smoothstep(0.0, fwidth(p.y) * 3.0, abs(p.y));
    float ay = 1.0 - smoothstep(0.0, fwidth(p.x) * 3.0, abs(p.x));
    ground = mix(ground, vec3(0.9, 0.1, 0.1), ax * fade);
    ground = mix(ground, vec3(0.1, 0.9, 0.1), ay * fade);
    line = max(line, max(ax, ay) * fade);
  }
#if MODE == 3
  if (line < 0.3) discard;
  color = vec4(0.1, 1.0, 1.0, 1.0);
#else
  color = vec4(mix(ground, vec3(1.0), line * (dir.z < 0.0 ? 0.8 : 0.0)), 1.0);
#endif
}
)";

struct FillConstants {
  float inv_view_proj[16];
  float rect[4];
  float origin[4];
};

}  // namespace

void Renderer::QueueSceneFill(uint32_t seq, const uint32_t* gamma_ramp) {
  if (hdr_) std::memcpy(scene_gamma_ramp_, gamma_ramp, sizeof(scene_gamma_ramp_));
  capture_frame_ = false;  // B-220: the scene's marker ends a capture frame's scene
  // B-210 diagnostics (BOTS_HYBRID_DROP_LOG=<n>): a marker replaced before any draw reached it drew no scene.
  static int drop_log = [] { const char* v = std::getenv("BOTS_HYBRID_DROP_LOG"); return v ? std::atoi(v) : 0; }();
  if (scene_fill_seq_ && N1ViewLogOn() && N1ViewLogGate(0x6000, 0))
    REXLOG_INFO("viewlog: marker {} was replaced by marker {} before any draw carried it", scene_fill_seq_, seq);
  if (scene_fill_seq_ && drop_log > 0) {
    --drop_log;
    REXLOG_INFO("hybrid fill: marker {} drew no scene: no draw before marker {}", scene_fill_seq_, seq);
  }
  scene_fill_seq_ = seq;
}

#ifdef BOTS_N1FFI
namespace {
struct N1Host {
  N1Renderer* r = nullptr;
  VkFormat format = VK_FORMAT_UNDEFINED;
  bool failed = false;
  uint32_t budget = 8;
  HybridScene scene;  // the newest one taken from the game
  std::unordered_map<const char*, uint32_t> meshes, materials, lights, skel_meshes, envs, pmaterials, pmeshes;
  std::unordered_map<const char*, uint32_t> tree_comps, tree_assets;
  std::vector<N1Tree> trees;
  std::vector<N1Emitter> emitters;
  std::vector<float> quad_rows;  // B-229 single-quad debug: the kept particles' rows
  uint64_t quad_logged = 0;      // scene frame of the last "hybrid quad" log line
  std::vector<N1Instance> instances;
  uint64_t unmasked_light_revision = 0;
  std::vector<N1LiveMaterial> live_materials;
  std::vector<N1Decal> decals;
  std::vector<N1SkelInstance> skeletal;
  std::vector<uint32_t> skel_materials;
  std::vector<uint32_t> material_handles;
  // Stats since the last log line.
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
  double log_seconds = 5, host_ms = 0, record_ms = 0, build_ms = 0, feed_ms = 0, lighting_ms = 0, particles_ms = 0;
  uint64_t frames = 0, draws = 0, triangles = 0, scenes = 0, light_updates = 0, verified = 0, verify_bad = 0;
  uint32_t cam_seq = 0;  // the camera n1 drew the last frame with
  // Waits for the marker's own scene (BOTS_N1_SCENE_WAIT_MS) and frames still drawn from an older one, per window.
  double wait_ms = 0;
  uint64_t waits = 0, wait_timeouts = 0, drawn_behind = 0;
  bool wait_off = false;
  // n1_record wall time: worst frame and frames over 20 ms in the window (a compile on the render thread shows here).
  double record_max_ms = 0;
  uint64_t record_over_20 = 0;
  std::unordered_set<const char*> grades_asked;  // B-248: MaterialEffect paths (interned) already handed to n1_prewarm_grade
  bool handover_logged = false;
  uint32_t slow_logged = 0;  // B-248: "slow frame" lines written
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  // The startup step (n1_precompile_*): when it began, and whether its result has been logged.
  std::chrono::steady_clock::time_point precompile_started{};
  bool precompile_logged = false;
  double port_note_s = 60;  // B-243: next "the port draws the scene" note, seconds into the step
  N1Stats last{};
  // B-199 level preload: the load counters as of the last note (for per-frame deltas), when n1 last drew a scene,
  // packages handed to n1, and the knobs: render-thread ms per loading-screen frame for loads (BOTS_N1_LOAD_MS), the
  // longest hold at level start (BOTS_N1_PRELOAD_HOLD_S, 0: none), the gap that counts as a level start.
  N1Stats prev{};
  std::chrono::steady_clock::time_point last_scene{};
  bool any_scene = false;
  uint32_t packages = 0, holds = 0;
  double load_ms = 4, hold_s = 30, gap_s = 0.5;
  // B-287: a gap at least this long (s) is a level change: n1 gives back what the last levels didn't use.
  double evict_gap_s = 3;
  // B-221: the handover to n1 (HybridState::n1_ready) waits, up to `ready_wait_s` after the startup step, for the
  // front-end preload to drain, so the title is never frozen by the level-resume hold. BOTS_N1_BOOT_SPREAD=0: no wait.
  double ready_wait_s = 30;
  bool step_done = false, ready_set = false;
  std::chrono::steady_clock::time_point step_done_at{};
};

// Folds the load counters' change since the last call into the frame note.
void NoteLoads(N1Host* host, const N1Stats& st, Renderer::N1FrameNote& note) {
  const N1Stats& p = host->prev;
  note.applied += st.applied - p.applied;
  note.apply_ms += double(st.apply_ms - p.apply_ms);
  note.apply_max_ms = std::max(note.apply_max_ms, double(st.apply_max_ms) > double(p.apply_max_ms) ? double(st.apply_max_ms) : 0.0);
  note.lazy += (st.lazy_meshes + st.lazy_materials + st.lazy_lights + st.lazy_skel + st.lazy_particles + st.lazy_trees) -
               (p.lazy_meshes + p.lazy_materials + p.lazy_lights + p.lazy_skel + p.lazy_particles + p.lazy_trees);
  note.late_skips += st.late_skips - p.late_skips;
  note.textures += st.textures_added - p.textures_added;
  note.meshes += st.meshes_added - p.meshes_added;
  note.bytes += st.upload_bytes - p.upload_bytes;
  host->prev.applied = st.applied, host->prev.apply_ms = st.apply_ms, host->prev.apply_max_ms = st.apply_max_ms;
  host->prev.lazy_meshes = st.lazy_meshes, host->prev.lazy_materials = st.lazy_materials;
  host->prev.lazy_lights = st.lazy_lights, host->prev.lazy_skel = st.lazy_skel;
  host->prev.lazy_particles = st.lazy_particles, host->prev.lazy_trees = st.lazy_trees;
  host->prev.late_skips = st.late_skips, host->prev.textures_added = st.textures_added;
  host->prev.meshes_added = st.meshes_added, host->prev.upload_bytes = st.upload_bytes;
}

// Hands the packages the game opened since the last call to n1 (hybrid.cpp's CreateFile hook).
void TakePackages(N1Host* host, HybridState* state) {
  if (!state || !host->r) return;
  std::vector<std::string> pkgs;
  {
    std::lock_guard lock(state->package_mutex);
    pkgs.swap(state->packages);
  }
  for (const std::string& p : pkgs) host->packages += uint32_t(n1_preload_package(host->r, p.c_str()) > 0);
}
uint32_t Handle(std::unordered_map<const char*, uint32_t>& map, const char* path, N1Renderer* r,
                uint32_t (*make)(N1Renderer*, const char*)) {
  if (!path) return N1_NONE;
  auto it = map.find(path);
  if (it == map.end()) it = map.emplace(path, make(r, path)).first;
  return it->second;
}
const char* EnvOr(const char* name, const char* fallback) {
  const char* v = std::getenv(name);
  return v && *v ? v : fallback;
}
}  // namespace

// Makes the n1 renderer for colour target `format` (the guest's 8-bit colour target; DrawSceneN1 remakes it if the
// first scene arrives in another). Called at start-up so the startup step can run before the first level.
void* Renderer::EnsureN1(VkFormat format) {
  auto* host = static_cast<N1Host*>(n1_host_);
  if (host) return host;
  host = new N1Host;
  n1_host_ = host;
  host->budget = uint32_t(std::atoi(EnvOr("BOTS_N1_BUDGET", "8")));
  host->load_ms = std::atof(EnvOr("BOTS_N1_LOAD_MS", "4"));
  host->hold_s = std::atof(EnvOr("BOTS_N1_PRELOAD_HOLD_S", "30"));
  host->evict_gap_s = std::atof(EnvOr("BOTS_N1_EVICT_GAP_S", "3"));
  host->ready_wait_s = std::atoi(EnvOr("BOTS_N1_BOOT_SPREAD", "1")) != 0 ? std::atof(EnvOr("BOTS_N1_BOOT_WAIT_S", "30")) : 0;
  host->log_seconds = std::atof(EnvOr("BOTS_N1_LOG", "60"));  // players: a line a minute; test launchers set 5
  N1Init init{};
  init.get_instance_proc_addr = DrShim::Active() ? DrShim::WrappedGetInstanceProcAddr()
                                                 : device_->vulkan_instance()->functions().vkGetInstanceProcAddr;
  init.instance = device_->vulkan_instance()->instance();
  init.physical_device = device_->physical_device();
  init.device = device_->device();
  init.color_format = format;
  // Players' defaults: the cooked packages under the game data root, the asset cache under the cache root (beside the
  // native renderer's shader cache, so a read-only install folder is fine).
  init.cooked_dir = EnvOr("BOTS_N1_COOKED", n1_cooked_dir_.empty() ? "game/C1Game/CookedXenon" : n1_cooked_dir_.c_str());
  init.cache_dir = EnvOr("BOTS_N1_CACHE", n1_cache_dir_.empty() ? "cache/n1" : n1_cache_dir_.c_str());
  init.loader_threads = uint32_t(std::atoi(EnvOr("BOTS_N1_THREADS", "2")));
  init.hdr = hdr_ && format == VK_FORMAT_R16G16B16A16_SFLOAT;
  const auto msaa = rex::cvar::GetFlagByName("msaa");
  init.msaa = msaa == "4x" || msaa == "4x-sgssaa" ? 4 : msaa == "2x" || msaa == "2x-sgssaa" ? 2 : 1;
  if (msaa == "2x-sgssaa" || msaa == "4x-sgssaa") {
    init.sgssaa = device_->properties().sampleRateShading;
    if (!init.sgssaa) {
      REXLOG_INFO("hybrid n1: per-sample shading unavailable, using MSAA");
      msaa_per_sample_unavailable_ = true;
    }
  }
  msaa_started_ = msaa;
  // n1's state messages (aa plan, AO and cache failures, ...) go to the game log, which the diagnostics file reads.
  n1_set_log(+[](uint32_t level, const char* message) {
    if (level >= 2) REXLOG_ERROR("{}", message);
    else if (level == 1) REXLOG_WARN("{}", message);
    else REXLOG_INFO("{}", message);
  });
  // The "Distortion" setting (applies at the start: it decides which materials and pipelines are built).
  n1_set_distortion(rex::cvar::Query<bool>("distortion") ? 1u : 0u);
  // God rays: off at the start skips building the mask's pipelines; DrawSceneN1 passes every later change per frame.
  n1_set_god_rays(GodRaysEnabled() ? 1u : 0u);
  const auto t0 = std::chrono::steady_clock::now();
  // The "Vertex lighting highlights" setting (applies at the start: every shader is built with it).
  n1_set_vertex_specular(rex::cvar::Query<bool>("vertex_specular") ? 1u : 0u);
  // The new renderer has no fallback: a start failure ends in the renderer start-failure box (native.cpp), whose text
  // points the player at the pre-1.0 renderer in the launcher. BOTS_TEST_N1_FAIL=1 forces it (tests).
  std::string failure;
  if (const char* v = std::getenv("BOTS_TEST_N1_FAIL"); v && *v == '1') {
    failure = "test: pretending the new renderer can't start";
  } else if (std::error_code ec; !std::filesystem::is_directory(bots::PathFromUtf8(init.cooked_dir), ec)) {
    failure = std::string("the game's data folder wasn't found: ") + init.cooked_dir;
  } else if ((host->r = n1_create(&init)) == nullptr) {
    failure = n1_last_error();
  }
  host->format = format;
  n1_tree_r_ = host->r;
  if (!host->r) {
    host->failed = true;
    REXLOG_ERROR("hybrid n1: n1_create failed: {}", failure);
    const HybridState* hs = FindHybridState();
    ShowStartFailure(DeviceDescription(), "the new renderer couldn't start: " + failure,
                     hs && hs->pick_pre1.load()
                         ? "You can still play with the pre-1.0 renderer (deprecated): choose \"Use the pre-1.0 "
                           "renderer\" and start the game again."
                         : "You can still play: open the launcher, choose \"Pre-1.0 renderer (deprecated)\" as the "
                           "Renderer, and press Play. If you start the game without the launcher, add "
                           "--renderer=pre1.");
  } else {
    REXLOG_INFO("hybrid n1: renderer up in {:.1f} ms (target format {})",
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), int(format));
    // "New renderer: separate shader modules": tell the game what Automatic is on this GPU, whatever was forced, so the launcher
    // can show it (setup/split_shaders_choice.h).
    N1SplitEntries split{};
    if (n1_split_entries(&split) == 0 && split.valid) {
      if (const HybridState* hs = FindHybridState())
        if (auto sink = hs->n1_split_auto.load(std::memory_order_acquire))
          sink(bots::setup::FormatSplitShadersAuto(split.auto_on != 0, split.reason ? split.reason : "").c_str());
    }
    // Most Android GPUs have no BC formats: n1 then decodes the game's DXT textures on the CPU (n1ffi bcdec.rs).
    if (!bc_textures_)
      REXLOG_INFO("hybrid n1: no BC texture formats on this GPU: textures are decoded on the CPU");
  }
  return host;
}

// B-221: tells the game thread that n1 draws the scene from here (HybridState::n1_ready). With the startup step done,
// it still waits (up to BOTS_N1_BOOT_WAIT_S, the port drawing the scene meanwhile) while n1 has front-end loads to
// finish: n1's first scene frame holds the level resume until they are in, and at the title that is a frozen screen.
// The loads run in the frames the port draws (PumpN1Uploads), the way they do behind a loading screen.
static void MaybeSetN1Ready(N1Host* host) {
  HybridState* hs = FindHybridState();
  if (!hs || host->ready_set) return;
  const double waited =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - host->step_done_at).count();
  if (host->ready_wait_s > 0 && waited < host->ready_wait_s) {
    N1Stats st{};
    n1_load_stats(host->r, &st);
    bool queued;
    {
      std::lock_guard lock(hs->package_mutex);
      queued = !hs->packages.empty();
    }
    if (queued || st.preload_pending || st.copies_pending || st.preload_scanning) return;
  }
  host->ready_set = true;
  if (!hs->n1_ready.exchange(1, std::memory_order_release))
    REXLOG_INFO("hybrid n1: ready: n1 draws the scene from here (front-end preload waited {:.1f} s after the startup "
                "step)", waited);
}

// The startup step's share of the warm-up (renderer.h warmup_total/done): starts it once the hybrid scene is on, then
// follows its progress. Called from PumpWarmup every frame on the GPU thread.
void Renderer::PumpN1Warmup() {
  if (!n1_warm_started_) {
    HybridState* state = FindHybridState();
    if (!state || state->fill.load(std::memory_order_relaxed) != 4) return;
    n1_warm_started_ = true;
    auto* host = static_cast<N1Host*>(EnsureN1(hdr_ ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM));
    if (host && host->r) {
      if (n1_precompile_start(host->r) != 0) REXLOG_WARN("hybrid n1: startup step failed to start: {}", n1_last_error());
      host->precompile_started = std::chrono::steady_clock::now();
    }
  }
  auto* host = static_cast<N1Host*>(n1_host_);
  if (host && host->r && !host->precompile_logged && host->precompile_started.time_since_epoch().count()) {
    // B-243: the game draws its own scene until the step is done (hybrid.cpp) if it isn't held behind the renderer
    // screen (shader_progress.h; BOTS_PRECOMPILE_HOLD=0 skips that); say every minute that the step still runs.
    const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - host->precompile_started).count();
    if (waited >= host->port_note_s) {
      host->port_note_s += 60;
      HybridState* hs = FindHybridState();
      static const bool port = [] { const char* v = std::getenv("BOTS_N1_PORT_UNTIL_READY"); return !(v && v[0] == '0'); }();
      if (hs && !hs->n1_ready.load(std::memory_order_relaxed) && waited >= 60)
        REXLOG_INFO("hybrid n1: startup step still running after {:.0f} s; {}", waited,
                    port ? "the game is held, or the port draws the scene (BOTS_PRECOMPILE_HOLD=0)"
                         : "n1 draws what it has (BOTS_N1_PORT_UNTIL_READY=0)");
    }
  }
  if (host && host->r && host->step_done && !host->ready_set) MaybeSetN1Ready(host);
  if (!host || !host->r || host->precompile_logged) return;
  uint32_t done = 0, total = 0;
  const uint32_t state = n1_precompile_progress(host->r, &done, &total);
  if (InstrState* is = FindInstrState()) {
    is->n1_warm_state.store(state, std::memory_order_relaxed);
    is->n1_warm_done.store(done, std::memory_order_relaxed);
    is->n1_warm_total.store(total, std::memory_order_relaxed);
    if (state == 2)
      is->n1_warm_ms.store(uint64_t(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                              host->precompile_started).count()),
                           std::memory_order_relaxed);
  }
  if (state == 0) {  // B-243: no startup step to wait for (it failed to start): n1 draws from now, as before
    host->precompile_logged = true;
    if (HybridState* hs = FindHybridState(); hs && !hs->n1_ready.exchange(1, std::memory_order_release))
      REXLOG_INFO("hybrid n1: ready without a startup step: n1 draws the scene from here");
  } else if (state == 1) {
    n1_warm_total_ = std::max<size_t>(total, done + 1), n1_warm_done_ = done;
  } else if (state == 2) {
    n1_warm_total_ = n1_warm_done_ = 0;
    host->precompile_logged = true;
    REXLOG_INFO("hybrid n1: startup step done in {:.1f} s",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - host->precompile_started).count());
    // B-243: n1 can draw every frame complete from here; the game stops drawing its own scene (hybrid.cpp).
    // B-221: once the front-end preload is in as well (MaybeSetN1Ready, every frame from here).
    host->step_done = true, host->step_done_at = std::chrono::steady_clock::now();
    MaybeSetN1Ready(host);
  }
}

double Renderer::n1_seconds_since_resume() const {
  if (n1_resumed_.time_since_epoch().count() == 0) return -1;
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - n1_resumed_).count();
}

// B-248: the colour grade of the level's MaterialEffect is decoded from the packages on the first lighting feed that
// names it, 47 ms on the Mac, inside the n1 frame that takes the feed: the hand-over frame (n1 becoming ready after the
// startup step) and every level's first frame. The game publishes that feed before n1 takes it (during port frames
// too), so peek at it here and have n1 decode the grades on a background thread. BOTS_N1_GRADE_PREWARM=0: off.
static void PrewarmGrades(N1Host* host, HybridState* state) {
  static const bool on = [] { const char* v = std::getenv("BOTS_N1_GRADE_PREWARM"); return !(v && v[0] == '0'); }();
  if (!on || !state) return;
  std::vector<const char*> fresh;
  {
    std::lock_guard lock(state->scene_mutex);
    const HybridLighting& l = state->scene.light;
    if (!state->scene.light_pending || !l.has_fog_post) return;
    for (const char* m : l.post_materials)
      if (m && host->grades_asked.insert(m).second) fresh.push_back(m);
  }
  if (fresh.empty()) return;
  const int started = n1_prewarm_grade(host->r, fresh.data(), uint32_t(fresh.size()));
  REXLOG_INFO("hybrid n1: grade prewarm for {} MaterialEffect(s): {}", fresh.size(),
              started > 0 ? "started" : started == 0 ? "already known" : "failed");
}

// B-199: from EndFrame (GPU thread), every frame. Hands opened packages to n1; on a frame without a scene (a loading
// screen, a menu, a movie) applies n1's finished loads for up to BOTS_N1_LOAD_MS and records their texture copies
// into this frame's commands, so a level's assets come in while it loads instead of after it starts.
void Renderer::PumpN1Uploads() {
  auto* host = static_cast<N1Host*>(n1_host_);
  if (!host || !host->r || host->failed) return;
  TakePackages(host, FindHybridState());
  PrewarmGrades(host, FindHybridState());
  if (n1_drawn_ != n1_drawn_pumped_) {  // n1_record ran this frame and applied loads itself
    n1_drawn_pumped_ = n1_drawn_;
    return;
  }
  N1Stats st{};
  n1_load_stats(host->r, &st);
  if (!st.preload_pending && !st.copies_pending && !st.preload_scanning) return;
  uint64_t completed = stats_.flushes;
  for (const Submission& s : submissions_)
    if (s.pending) completed = std::min(completed, s.serial - 1);
  BeginCommands(kGpuDraw);
  EndRendering("n1 upload");
  const auto t0 = std::chrono::steady_clock::now();
  const int32_t n = n1_upload(host->r, cmd_, stats_.flushes + 1, completed, uint32_t(host->load_ms * 1000), &st);
  n1_note_.upload_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (n < 0) REXLOG_WARN("hybrid n1: n1_upload failed: {}", n1_last_error());
  NoteLoads(host, st, n1_note_);
}

// B-218: runs at IssueDraw's ring reservation (before the draw makes its uploads and descriptor sets), the last point
// before DrawSceneFill where a Flush is safe. Remakes the renderer for a new target format (DrawSceneN1 can't: it
// needs the GPU idle) and holds for the level preload at a level start.
// BOTS_N1_HOLD_IN_DRAW=1: the old behaviour (the hold inside the draw, flushing under it), kept for the B-218 A/B.
// BOTS_N1_TEST_REMAKES (B-223): a remake asked for although the format matches; PrepareSceneN1 clears it.
static bool test_remake_pending = false;

static bool HoldInDraw() {
  static const bool on = [] { const char* v = std::getenv("BOTS_N1_HOLD_IN_DRAW"); return v && std::atoi(v) != 0; }();
  return on;
}

void Renderer::PrepareSceneN1() {
  HybridState* state = FindHybridState();
  if (!state || state->fill.load(std::memory_order_relaxed) != 4 || HoldInDraw()) return;
  // Once per marker: the draws before the one that carries the scene (depth-only, too small) all come through here.
  if (n1_prepared_seq_ == scene_fill_seq_ && n1_remake_format_ == VK_FORMAT_UNDEFINED) return;
  n1_prepared_seq_ = scene_fill_seq_;
  auto* host = static_cast<N1Host*>(n1_host_);
  if (n1_remake_format_ != VK_FORMAT_UNDEFINED) {
    const VkFormat format = n1_remake_format_;
    n1_remake_format_ = VK_FORMAT_UNDEFINED;
    if (host && host->r && (host->format != format || test_remake_pending)) {
      const bool test = test_remake_pending;
      test_remake_pending = false;
      // The first scene is in another colour format than the one the renderer was made for: make it again (the
      // shader and pipeline caches make this quick). The GPU must be idle.
      REXLOG_WARN("hybrid n1: target format {} is not the renderer's {}; remaking it{}", int(format), int(host->format),
                  test ? " (BOTS_N1_TEST_REMAKES)" : "");
      Finish();
      n1_destroy(host->r);
      delete host;
      n1_host_ = host = nullptr;
      n1_warm_started_ = false;
      n1_warm_total_ = n1_warm_done_ = 0;
      host = static_cast<N1Host*>(EnsureN1(format));
      if (host->r) n1_precompile_start(host->r);
    }
  }
  if (!host || !host->r || host->failed) return;
  TakePackages(host, state);
  HoldN1Preload(host, true);
}

// Returns freed heap pages to the OS (glibc only; a no-op elsewhere).
static void TrimHostHeap() {
#if defined(__linux__) && !defined(__ANDROID__)
  static const bool on = [] {
    const char* v = std::getenv("BOTS_MALLOC_TRIM");
    return !(v && v[0] == '0');
  }();
  if (!on) return;
  const auto t0 = std::chrono::steady_clock::now();
  const int released = malloc_trim(0);
  REXLOG_INFO("hybrid n1: malloc_trim {} in {:.0f} ms", released ? "released memory" : "found nothing",
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
#endif
}

// B-199: the first scene after a gap (level start, end of a loading screen) waits, up to BOTS_N1_PRELOAD_HOLD_S, for
// the level preload: loads applied 8 ms at a time with a submit between (bounds staging memory). The guest waits
// with it, as for the pipeline warm-up. Streamed sublevels never hold: they load while the level plays.
// `may_flush` false (B-218: inside a draw): no hold, the scene draws with what has loaded.
void Renderer::HoldN1Preload(void* h, bool may_flush) {
  auto* host = static_cast<N1Host*>(h);
  const auto now = std::chrono::steady_clock::now();
  const bool resumed = !host->any_scene || std::chrono::duration<double>(now - host->last_scene).count() > host->gap_s;
  if (!resumed) {
    host->last_scene = now;
    return;
  }
  n1_resumed_ = now;
  // B-287: a long gap is a level change (a menu pause is shorter than a loading screen): release what the levels
  // before the last one used, before the new level loads (not with BOTS_N1_EVICT=0).
  const bool level_change =
      host->any_scene && std::chrono::duration<double>(now - host->last_scene).count() >= host->evict_gap_s;
  if (level_change) {
    const auto e0 = std::chrono::steady_clock::now();
    const uint32_t freed = n1_level_boundary(host->r);
    REXLOG_INFO("hybrid n1: level change: {} meshes released in {:.1f} ms", freed,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - e0).count());
  }
  // B-287: the level that starts now (the first one, or after a level change) loads again what its last visit used and
  // eviction gave back, in the preload hold below.
  if (level_change || !host->any_scene) {
    std::string map;
    if (HybridState* hs = FindHybridState()) {
      std::lock_guard lock(hs->map_mutex);
      map = hs->map_name;
    }
    if (!map.empty()) {
      const uint32_t q = n1_level_start(host->r, map.c_str());
      if (q) REXLOG_INFO("hybrid n1: level start {}: {} assets of its last visit requested again", map, q);
    }
  }
  N1Stats st{};
  n1_load_stats(host->r, &st);
  const uint64_t lazy0 = st.lazy_meshes + st.lazy_materials + st.lazy_lights + st.lazy_skel;
  uint32_t passes = 0;
  const bool work = st.preload_pending || st.copies_pending || st.preload_scanning;
  if (work && host->hold_s > 0 && !may_flush)
    REXLOG_WARN("hybrid n1: level resumed inside a draw: no preload hold ({} loads to go)", st.preload_pending);
  while (may_flush && host->hold_s > 0 && (st.preload_pending || st.copies_pending || st.preload_scanning)) {
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - now).count() > host->hold_s) {
      REXLOG_WARN("hybrid n1: preload hold gave up after {:.0f} s with {} loads to go", host->hold_s,
                  st.preload_pending);
      break;
    }
    uint64_t completed = stats_.flushes;
    for (const Submission& s : submissions_)
      if (s.pending) completed = std::min(completed, s.serial - 1);
    BeginCommands(kGpuDraw);
    EndRendering("n1 preload hold");
    if (n1_upload(host->r, cmd_, stats_.flushes + 1, completed, 8000, &st) < 0) {
      REXLOG_WARN("hybrid n1: n1_upload failed: {}", n1_last_error());
      break;
    }
    Flush();
    ++passes;
    if (!st.applied || st.preload_pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const auto end = std::chrono::steady_clock::now();
  const double held = std::chrono::duration<double, std::milli>(end - now).count();
  NoteLoads(host, st, n1_note_);
  if (passes) {
    n1_note_.held = true, n1_note_.hold_ms += held;
    ++host->holds;
  }
  REXLOG_INFO("hybrid n1: level resumed: preload hold {:.0f} ms ({} passes), {} packages scanned, {} preload "
              "requests, {} loads applied, {:.1f} MB to the GPU ({} textures, {} meshes), {} lazy loads so far, "
              "{} still pending",
              held, passes, host->packages, st.preload_requests, st.applied, double(st.upload_bytes) / 1048576.0,
              st.textures_added, st.meshes_added, lazy0, st.preload_pending);
  // The hold has just freed a level's worth of assets: glibc keeps that memory in its per-thread arenas, so a Deck
  // sees about 0.8 GB more resident than the live data needs. Give it back here, where a pause is already expected.
  // BOTS_MALLOC_TRIM=0 turns this off.
  TrimHostHeap();
  if (passes) BeginCommands(kGpuDraw);
  // From the end of the hold: from its start, the next scene saw the hold as a gap and "resumed" again.
  host->any_scene = true, host->last_scene = end;
}

bool Renderer::GodRaysEnabled() {
  const bool on = bots::setup::GodRaysOn(rex::cvar::GetFlagByName("god_rays"));
  const uint32_t state = on ? 2 : 1;
  if (god_rays_logged_.exchange(state) != state) REXLOG_INFO("god rays: {}", on ? "on" : "off");
  return on;
}

bool Renderer::DrawSceneN1(Image& target, const HybridCamera& cam, const VkRect2D& area, uint32_t view_index) {
  HybridState* state = FindHybridState();
  auto* host = static_cast<N1Host*>(n1_host_);
  // Test knob: BOTS_N1_TEST_REMAKES=N remakes the renderer on the first N scenes as a format change would, so the
  // renderer is destroyed while its startup step is still running (B-223).
  static int test_remakes = std::atoi(EnvOr("BOTS_N1_TEST_REMAKES", "0"));
  if (host && host->r && test_remakes > 0 && !test_remake_pending) {
    --test_remakes;
    test_remake_pending = true;
  }
  if (host && host->r && (target.format != host->format || test_remake_pending)) {
    if (scene_mid_draw_) {
      // B-218: remaking needs the GPU idle (a Finish), which can't happen inside a draw: PrepareSceneN1 does it at
      // the next draw's reservation; this scene is skipped.
      n1_remake_format_ = target.format;
      return false;
    }
    n1_remake_format_ = target.format;
    PrepareSceneN1();
    host = static_cast<N1Host*>(n1_host_);
  }
  if (!host) {
    host = static_cast<N1Host*>(EnsureN1(target.format));
    if (host->r) n1_precompile_start(host->r);
  }
  if (host->failed) return false;
  TakePackages(host, state);
  HoldN1Preload(host, !scene_mid_draw_ || HoldInDraw());
  const auto t0 = std::chrono::steady_clock::now();
  const double feed_ms_before = host->feed_ms;
  {
    // The marker can reach the render thread before the game has published its frame's scene (the feed runs at the next
    // tick's input poll). The older scene would then be drawn: with the marker's camera everything riding the camera
    // (the Humvee, 50 on the gun) jumps back a frame and forward again, the doubling; with the scene's own camera the
    // last frame repeats and the next is skipped. Wait briefly for it (BOTS_N1_SCENE_WAIT_MS, default 6, 0 off). After a
    // timeout (menus, a stalled feed) no more waits until a scene catches up with its marker.
    static const int wait_ms = std::atoi(EnvOr("BOTS_N1_SCENE_WAIT_MS", "6"));
    std::unique_lock lock(state->scene_mutex);
    const auto behind = [&] { return std::max(state->scene.cam_seq, host->scene.cam_seq) < cam.seq; };
    if (wait_ms > 0 && !host->wait_off && host->scene.frame && behind()) {
      const auto w0 = std::chrono::steady_clock::now();
      const bool got = state->scene_cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return !behind(); });
      host->wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
      ++host->waits, host->wait_timeouts += !got, host->wait_off = !got;
    }
    if (host->unmasked_light_revision != state->unmasked_light_revision) {
      std::vector<N1UnmaskedLight> lights;
      lights.reserve(state->unmasked_lights.size());
      for (const auto& l : state->unmasked_lights) {
        lights.push_back({l.receiver, {l.guid[0], l.guid[1], l.guid[2], l.guid[3]}});
      }
      n1_set_unmasked_lights(host->r, lights.data(), uint32_t(lights.size()));
      host->unmasked_light_revision = state->unmasked_light_revision;
    }
    if (state->scene.frame > host->scene.frame) {
      std::swap(host->scene, state->scene), ++host->scenes;
      host->lighting_ms += host->scene.lighting_ms;  // every build, changed or not
    }
  }
  // Lights, fog and post: handed over when the game built a new set (every BOTS_N1_FEED_EVERY game frames). Binary
  // records (B-188); the JSON text only for BOTS_N1_FEED=json, and both compared with BOTS_N1_FEED_VERIFY=1.
  if (host->scene.light_pending) {
    const auto f0 = std::chrono::steady_clock::now();
    HybridLighting& l = host->scene.light;
    std::vector<const char*> paths = l.paths;
    N1FeedBin fb{};
    static_assert(sizeof(N1FeedLight) == sizeof(HybridLight) && sizeof(N1FeedFog) == sizeof(HybridFog) &&
                  sizeof(N1FeedPost) == sizeof(HybridPost));
    fb.version = N1_FEED_VERSION;
    fb.flags = l.has_fog_post ? N1_FEED_FOG_POST : 0;
    fb.light_count = uint32_t(l.lights.size());
    fb.sh_count = uint32_t(l.sh.size() / 27);
    fb.lights = reinterpret_cast<const N1FeedLight*>(l.lights.data());
    fb.sh = l.sh.data();
    fb.light_guids = l.light_guids.empty() ? nullptr : l.light_guids.front().data();
    fb.light_channels = l.light_channels.data();
    std::memcpy(&fb.fog, &l.fog, sizeof(fb.fog));
    std::memcpy(&fb.post, &l.post, sizeof(fb.post));
    if (l.has_fog_post && !l.post_materials.empty()) {  // consecutive paths, the count in post flags bits 24..27
      fb.post.material_effect = uint32_t(paths.size());
      fb.post.flags |= uint32_t(l.post_materials.size()) << 24;
      paths.insert(paths.end(), l.post_materials.begin(), l.post_materials.end());
    }
#if N1_FEED_VERSION >= 3
    // B-266: the post materials' live scalar parameters; names go in the path table.
    std::vector<N1FeedParam> params;
    if (l.has_fog_post && !l.post_materials.empty())
      for (const HybridPostParam& q : l.post_params) {
        params.push_back({q.material, uint32_t(paths.size()), q.value});
        paths.push_back(q.name);
      }
    fb.param_count = uint32_t(params.size());
    fb.params = params.data();
#endif
    fb.path_count = uint32_t(paths.size());
    fb.paths = paths.data();
    if (n1_set_feed_bin(host->r, &fb) != 0) REXLOG_WARN("hybrid n1: n1_set_feed_bin failed: {}", n1_last_error());
    if (l.has_fog_post) n1_set_fog_volumes(host->r, l.fogvols.data(), uint32_t(l.fogvols.size() / 12));
    if (!host->scene.lighting.empty()) {  // BOTS_N1_FEED_VERIFY=1
      const int diffs = n1_check_feed(host->scene.lighting.data(), uint32_t(host->scene.lighting.size()), &fb);
      ++host->verified;
      if (diffs != 0 && host->verify_bad++ < 8)
        REXLOG_WARN("hybrid n1: feed verify: {} differences: {}", diffs, n1_last_error());
    }
    host->feed_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - f0).count();
    host->light_updates++;
    host->scene.light_pending = false;
    host->scene.lighting.clear();
  } else if (!host->scene.lighting.empty()) {
    const auto f0 = std::chrono::steady_clock::now();
    if (n1_set_feed(host->r, host->scene.lighting.data(), uint32_t(host->scene.lighting.size())) != 0)
      REXLOG_WARN("hybrid n1: n1_set_feed failed: {}", n1_last_error());
    host->feed_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - f0).count();
    host->light_updates++;
    host->scene.lighting.clear();
  }
  // Handles by interned path (the game never frees the strings). The light first: it names the level package that
  // mesh and material lookups then prefer.
  host->instances.clear();
  host->material_handles.clear();
  for (const HybridScene::Instance& in : host->scene.instances) {
    N1Instance& out = host->instances.emplace_back();
    std::memcpy(out.transform, in.transform, sizeof(out.transform));
    out.light = Handle(host->lights, in.light, host->r, n1_light);
    out.mesh = Handle(host->meshes, in.mesh, host->r, n1_mesh);
    out.env = Handle(host->envs, in.env, host->r, n1_env);
    out.scene_info = in.scene_info;
    out.casts_dynamic_shadow = in.casts_dynamic_shadow;
    out.light_channels = in.light_channels;
    std::memcpy(out.sky, in.sky, sizeof(out.sky));
    out.sun_excluded = in.sun_excluded;
    out.occluder = in.occluder;
    out.motion_blur_scale = in.motion_blur_scale;
    out.mat_offset = uint32_t(host->material_handles.size());
    out.mat_count = in.mat_count;
    for (uint32_t i = 0; i < in.mat_count; ++i)
      host->material_handles.push_back(Handle(host->materials, host->scene.materials[in.mat_offset + i], host->r,
                                              n1_material));
  }
  // cooked material instances whose live parameters differ from the cooked file (BOTS_N1_FOCUS=0: none).
  host->live_materials.clear();
  for (const HybridScene::LiveMaterial& in : host->scene.live_materials)
    host->live_materials.push_back({Handle(host->materials, in.base, host->r, n1_material),
                                    Handle(host->materials, in.variant, host->r, n1_material)});
  n1_set_live_materials(host->r, host->live_materials.data(), uint32_t(host->live_materials.size()));
  // B-228 decals: receivers are indices into `instances` (one per scene instance, same order).
  static_assert(sizeof(N1Decal) == 192, "N1Decal layout");
  host->decals.clear();
  for (const HybridScene::Decal& in : host->scene.decals) {
    N1Decal& out = host->decals.emplace_back();
    out = {};
    out.material = Handle(host->materials, in.material, host->r, n1_material);
    out.id = in.id;
    out.receiver_offset = in.receiver_offset, out.receiver_count = in.receiver_count;
    std::memcpy(out.planes, in.planes, sizeof(out.planes));
    std::memcpy(out.location, in.location, sizeof(out.location));
    std::memcpy(out.tangent, in.tangent, sizeof(out.tangent));
    std::memcpy(out.binormal, in.binormal, sizeof(out.binormal));
    std::memcpy(out.normal, in.normal, sizeof(out.normal));
    out.width = in.width, out.height = in.height, out.backface_angle = in.backface_angle, out.flags = in.flags;
    std::memcpy(out.tile, in.tile, sizeof(out.tile));
    std::memcpy(out.offset, in.offset, sizeof(out.offset));
  }
  n1_set_decals(host->r, host->decals.data(), uint32_t(host->decals.size()), host->scene.decal_receivers.data(),
                uint32_t(host->scene.decal_receivers.size()));
  // Skinned primitives: bones are passed as published (n1 rebuilds unset ones from the reference pose).
  static_assert(sizeof(N1SkelInstance) == 144, "N1SkelInstance layout");
  host->skeletal.clear();
  host->skel_materials.clear();
  for (const HybridScene::Skel& in : host->scene.skeletal) {
    N1SkelInstance& out = host->skeletal.emplace_back();
    std::memcpy(out.transform, in.transform, sizeof(out.transform));
    std::memcpy(out.bounds, in.bounds, sizeof(out.bounds));
    out.mesh = Handle(host->skel_meshes, in.mesh, host->r, n1_skel_mesh);
    out.env = Handle(host->envs, in.env, host->r, n1_env);
    out.bone_offset = in.bone_offset, out.bone_count = in.bone_count;
    out.flags = in.flags;  // B-277(e): bSpecialHighlight -> n1 draws the enemy outline (BOTS_N1_OUTLINE=0: off)
    out.scene_info = in.scene_info;
    std::memcpy(out.sky, in.sky, sizeof(out.sky));
    out.motion_blur_scale = in.motion_blur_scale;
    out.lod = in.lod;  // B-265: n1 rebuilds bones outside this LOD (BOTS_N1_LOD_BONES=0: off)
    out.mat_offset = uint32_t(host->skel_materials.size());
    out.mat_count = in.mat_count;
    for (uint32_t i = 0; i < in.mat_count; ++i)
      host->skel_materials.push_back(Handle(host->materials, host->scene.materials[in.mat_offset + i], host->r,
                                            n1_material));
  }
  // Particles: emitters by interned material and mesh path; the rows are the game's copy of the particle data.
  host->emitters.clear();
  for (const HybridScene::Emitter& in : host->scene.emitters) {
    N1Emitter& out = host->emitters.emplace_back();
    out = {};
    out.kind = in.kind, out.align = in.align, out.sub_h = in.sub_h, out.sub_v = in.sub_v;
    out.sub_method = in.sub_method, out.local_space = in.local_space, out.lock_axis = in.lock_axis;
    out.material = Handle(host->pmaterials, in.material, host->r, n1_pmaterial);
    out.mesh = Handle(host->pmeshes, in.mesh, host->r, n1_pmesh);
    out.count = in.count, out.row_offset = in.row_offset, out.row_floats = in.row_floats;
    std::memcpy(out.origin, in.origin, sizeof(out.origin));
    std::memcpy(out.transform, in.transform, sizeof(out.transform));
    std::memcpy(out.sort_origin, in.sort_origin, sizeof(out.sort_origin));
    out.pad1 = float(state->n1_variant.load(std::memory_order_acquire));  // B-236 debug A/B (0: none)
  }
  if (state->quad_on.load(std::memory_order_acquire)) {
    // B-229 single-quad debug (HybridState::quad_*): keep the n nearest matching sprite particles, one emitter each.
    std::string word;
    uint32_t want = 0;
    float max_dist = 0;
    bool whole = false;
    uint32_t variant = 0;
    {
      std::lock_guard lock(state->quad_mutex);
      word = state->quad_word, want = state->quad_n, max_dist = state->quad_max_dist, whole = state->quad_emitter;
      variant = state->quad_variant;
    }
    struct Pick {
      float d2;
      size_t emitter;
      uint32_t row;
      float p[3];
    };
    std::vector<Pick> picks;
    for (size_t i = 0; i < host->scene.emitters.size(); ++i) {
      const HybridScene::Emitter& in = host->scene.emitters[i];
      if (in.kind != 0 || !in.material || !std::strstr(in.material, word.c_str()) || in.row_floats < 15) continue;
      for (uint32_t k = 0; k < in.count; ++k) {
        const float* r = host->scene.particle_rows.data() + in.row_offset + size_t(k) * in.row_floats;
        float p[3] = {r[0], r[1], r[2]};
        if (in.local_space) {
          const float* m = in.transform;
          for (int c = 0; c < 3; ++c) p[c] = r[0] * m[c] + r[1] * m[4 + c] + r[2] * m[8 + c] + m[12 + c];
        }
        float d2 = 0;
        for (int c = 0; c < 3; ++c) d2 += (p[c] - cam.location[c]) * (p[c] - cam.location[c]);
        if (max_dist > 0 && d2 > max_dist * max_dist) continue;
        picks.push_back({d2, i, k, {p[0], p[1], p[2]}});
      }
    }
    std::sort(picks.begin(), picks.end(), [](const Pick& a, const Pick& b) { return a.d2 < b.d2; });
    if (picks.size() > want) picks.resize(want);
    host->quad_rows.clear();
    std::vector<N1Emitter> kept;
    std::vector<float> keep_pos;
    for (const Pick& pk : picks) {
      const HybridScene::Emitter& in = host->scene.emitters[pk.emitter];
      N1Emitter e = host->emitters[pk.emitter];
      const float* r = host->scene.particle_rows.data() + in.row_offset + size_t(pk.row) * in.row_floats;
      if (whole) {
        // B-236: the port's kept draw is the whole emitter; give n1 the same particles, once per emitter.
        if (std::ranges::any_of(picks, [&](const Pick& o) { return &o < &pk && o.emitter == pk.emitter; })) continue;
        e.row_offset = uint32_t(host->quad_rows.size());
        const float* all = host->scene.particle_rows.data() + in.row_offset;
        host->quad_rows.insert(host->quad_rows.end(), all, all + size_t(in.count) * in.row_floats);
      } else {
        e.count = 1, e.row_offset = uint32_t(host->quad_rows.size());
        host->quad_rows.insert(host->quad_rows.end(), r, r + in.row_floats);
      }
      if (variant) e.pad1 = float(variant);  // B-236 debug: n1's sprite orientation variant (0: none)
      kept.push_back(e);
      keep_pos.insert(keep_pos.end(), pk.p, pk.p + 3);
      // A local-space emitter's port vertices carry the local position (the vertex shader applies LocalToWorld).
      if (in.local_space) keep_pos.insert(keep_pos.end(), r, r + 3);
      if (host->scene.frame >= host->quad_logged + 60 || host->scene.frame < host->quad_logged) {
        const auto row_text = [&](const float* x) {
          std::string s;
          for (uint32_t c = 0; c < in.row_floats; ++c) s += fmt::format("{}{:.4g}", c ? ", " : "", x[c]);
          return s;
        };
        REXLOG_INFO("hybrid quad: {} d {:.1f} at ({:.1f}, {:.1f}, {:.1f}) row [{}]", in.material, std::sqrt(pk.d2),
                    pk.p[0], pk.p[1], pk.p[2], row_text(r));
        if (whole) {
          REXLOG_INFO("hybrid quad: emitter n {} sub {}x{} method {} align {} local {} l2w row0 ({:.3f}, {:.3f}, {:.3f})",
                      e.count, e.sub_h, e.sub_v, e.sub_method, e.align, e.local_space, e.transform[0],
                      e.transform[1], e.transform[2]);
          for (uint32_t k = 0; k < in.count; ++k)
            REXLOG_INFO("hybrid quad:   row {} [{}]", k,
                        row_text(host->scene.particle_rows.data() + in.row_offset + size_t(k) * in.row_floats));
        }
      }
    }
    if (host->scene.frame >= host->quad_logged + 60 || host->scene.frame < host->quad_logged)
      host->quad_logged = host->scene.frame;
    {
      std::lock_guard lock(state->quad_mutex);
      state->quad_keep = std::move(keep_pos);
    }
    host->emitters = std::move(kept);
    n1_set_particles(host->r, host->emitters.data(), uint32_t(host->emitters.size()), host->quad_rows.data(),
                     uint32_t(host->quad_rows.size()));
  } else {
    n1_set_particles(host->r, host->emitters.data(), uint32_t(host->emitters.size()),
                     host->scene.particle_rows.data(), uint32_t(host->scene.particle_rows.size()));
  }
  host->trees.clear();
  for (const HybridScene::Tree& in : host->scene.trees) {
    N1Tree& out = host->trees.emplace_back();
    out = {};
    std::memcpy(out.transform, in.transform, sizeof(out.transform));
    out.component = Handle(host->tree_comps, in.component, host->r, n1_tree_component);
    out.asset = Handle(host->tree_assets, in.asset, host->r, n1_tree_asset);
    std::memcpy(out.rotation, in.rotation, sizeof(out.rotation));
  }
  n1_set_trees(host->r, host->trees.data(), uint32_t(host->trees.size()));
  n1_set_skeletal(host->r, host->skeletal.data(), uint32_t(host->skeletal.size()), host->scene.bones.data(),
                  uint32_t(host->scene.bones.size()), host->skel_materials.data(),
                  uint32_t(host->skel_materials.size()));
  if (host->scene.cam_seq >= cam.seq) host->wait_off = false;
  host->drawn_behind += host->scene.cam_seq < cam.seq;
  // The scene's own camera (HybridScene::cam_seq) when the ring still holds it; BOTS_N1_SCENE_CAMERA=0: the marker's.
  static const bool scene_camera = std::atoi(EnvOr("BOTS_N1_SCENE_CAMERA", "1")) != 0;
  const HybridCamera* view_cam = &cam;
  if (scene_camera && host->scene.cam_seq) {
    // A later view of a split-screen family keeps its own camera slot (cameras_extra) under the same seq.
    const HybridCamera& sc = view_index == 0
                                 ? state->cameras[host->scene.cam_seq % HybridState::kCameras]
                                 : state->cameras_extra[host->scene.cam_seq % HybridState::kCameras][view_index - 1];
    if (sc.seq == host->scene.cam_seq) view_cam = &sc;
  }
  host->cam_seq = view_cam->seq;
  {
    // B-292: the finished damage-texture readbacks go to n1 before its frame is recorded.
    if (damage_dirty_) damage_dirty_ = false, CaptureDamageTarget();
    uint64_t done = stats_.flushes;
    for (const Submission& sub : submissions_)
      if (sub.pending) done = std::min(done, sub.serial - 1);
    PumpDamage(host, done);
  }
  n1_set_debug_bits(host->r, state->n1_debug_bits.load(std::memory_order_acquire));  // B-230 debug A/B (0: none)
  n1_set_time(host->r, view_cam->time);  // materials' Time is the game's clock (tracer fades compare with it)
  // B-240: the view's screen fade (level fade-ins, cinematic cuts, death fades). The port applies it in its composite,
  // which the hybrid skips with the rest of the scene, so without this n1's frame never fades.
  // BOTS_N1_FADE=0: no fade (the old behaviour).
  static const bool fade_on = std::atoi(EnvOr("BOTS_N1_FADE", "1")) != 0;
  if (fade_on) n1_set_fade(host->r, view_cam->fade_scale, view_cam->fade_overlay);
  // B-446: the game's Brightness slider changes its display gamma, which the composite applies; the hybrid skips the
  // composite, so n1 takes the value here. BOTS_N1_BRIGHTNESS=0: always 2.2 (the old behaviour).
  static const bool brightness_on = std::atoi(EnvOr("BOTS_N1_BRIGHTNESS", "1")) != 0;
  if (brightness_on) n1_set_display_gamma(host->r, view_cam->display_gamma);
  // #56: the "Pause background blur" setting (off: the pause menu's backdrop is tinted, not blurred).
  n1_set_pause_blur(rex::cvar::Query<bool>("pause_blur") ? 1u : 0u);
  N1Camera camera{};
  std::memcpy(camera.view, view_cam->view, sizeof(camera.view));
  std::memcpy(camera.proj, view_cam->proj, sizeof(camera.proj));
  std::memcpy(camera.location, view_cam->location, sizeof(camera.location));
  camera.god_exposure = view_cam->god_exposure;
  std::memcpy(camera.god_screen, view_cam->god_screen, sizeof(camera.god_screen));
  // UE3's infinite perspective: proj[14] = -near * proj[10].
  camera.near_plane = view_cam->proj[10] != 0 ? -view_cam->proj[14] / view_cam->proj[10] : 5.0f;
  // Take the camera from the same snapshot as the meshes.
  // n1 can redraw a scene after the live camera has moved on.
  const auto motion_blur = ParseMotionBlur(rex::cvar::GetFlagByName("motion_blur"));
  if (motion_blur != MotionBlurMode::kOff && view_cam->seq == host->scene.cam_seq) {
    camera.motion_seq = view_cam->seq;
    camera.motion_time = view_cam->real_time;
    camera.motion_world_time = view_cam->time;
    camera.motion_state = view_cam->view_state;
    camera.motion_scene = view_cam->scene;
    camera.motion_stretch = view_cam->motion_stretch;
    camera.motion_mode = static_cast<uint32_t>(motion_blur);
    std::copy(view_cam->motion_blur.begin(), view_cam->motion_blur.end(), camera.motion_blur);
  }
  N1Target t{};
  t.ambient_occlusion_strength = rex::cvar::Query<bool>("ambient_occlusion")
                                    ? float(std::clamp(rex::cvar::Query<double>("ambient_occlusion_strength"), 0.0, 6.0))
                                    : 0.0f;
  t.high_character_shadows = rex::cvar::Query<bool>("high_character_shadows");
  t.anisotropic_filtering = uint32_t(rex::cvar::Query<int32_t>("anisotropic_filtering"));
  t.bloom = rex::cvar::Query<bool>("bloom");
  t.depth_of_field = rex::cvar::Query<bool>("depth_of_field");
  t.god_rays = GodRaysEnabled();
  t.view = target.view;
  t.layout = VK_IMAGE_LAYOUT_GENERAL;
  t.width = target.width, t.height = target.height;
  t.x = area.offset.x, t.y = area.offset.y, t.w = area.extent.width, t.h = area.extent.height;
  t.clear = 1;  // the host covers the whole view every frame
  // BOTS_N1_CLEAR="r,g,b": what n1 clears the view to (the parity harness uses a colour no scene has, to find pixels n1
  // left empty).
  static const std::array<float, 3> clear = [] {
    std::array<float, 3> c{0.32f, 0.40f, 0.50f};
    if (const char* v = std::getenv("BOTS_N1_CLEAR")) std::sscanf(v, "%f,%f,%f", &c[0], &c[1], &c[2]);
    return c;
  }();
  t.clear_color[0] = clear[0], t.clear_color[1] = clear[1], t.clear_color[2] = clear[2], t.clear_color[3] = 1.0f;
  // Serials: this command buffer is submitted as stats_.flushes + 1; everything older than the oldest submission
  // not yet waited for is done.
  uint64_t completed = stats_.flushes;
  for (const Submission& s : submissions_)
    if (s.pending) completed = std::min(completed, s.serial - 1);

  BeginCommands(kGpuDraw);
  EndRendering("hybrid n1");
  Image* const write_image = &target;
  Access({}, {&write_image, 1});
  if (gpu_timing_) GpuLabel(kGpuDraw, "hybrid n1");
  const auto t1 = std::chrono::steady_clock::now();
  N1Stats st{};
  if (hdr_) {
    N1Hdr hdr{
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_paper_white"), 80.0, 500.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_peak"), 200.0, 10000.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_ui_white"), 40.0, 500.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_exposure"), -4.0, 4.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_contrast"), 0.25, 2.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_highlights"), 0.25, 2.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_shadows"), 0.25, 2.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_saturation"), 0.25, 2.0)),
        float(std::clamp(rex::cvar::Query<double>("vulkan_hdr_middle_gray"), 0.05, 0.5))};
    hdr.peak = std::max(hdr.peak, hdr.paper_white);
    std::memcpy(hdr.gamma_ramp, scene_gamma_ramp_, sizeof(hdr.gamma_ramp));
    n1_set_hdr(host->r, &hdr);
  }
  // B-054: anti-aliasing and sharpening of the finished scene (the HUD is drawn after n1, so it is not filtered). Read
  // every frame, so the settings take effect live.
  n1_set_aa(host->r, bots::aa::Mode(rex::cvar::Query<std::string>("anti_aliasing")),
            bots::aa::Sharpening(rex::cvar::Query<double>("sharpening")));
  const int32_t rc = n1_record(host->r, cmd_, &t, &camera, host->instances.data(), uint32_t(host->instances.size()),
                               host->material_handles.data(), uint32_t(host->material_handles.size()),
                               stats_.flushes + 1, completed, host->budget, &st);
  const auto t2 = std::chrono::steady_clock::now();
  bound_pipeline_ = VK_NULL_HANDLE;
  dynamic_valid_ = false;
  if (rc != 0) {
    REXLOG_ERROR("hybrid n1: n1_record failed: {}", n1_last_error());
    host->failed = true;
    if (InstrState* is = FindInstrState()) is->n1_failed.store(1, std::memory_order_relaxed);
    return false;
  }
  target.Use(uint32_t(t.x) + t.w, uint32_t(t.y) + t.h);
  target.hdr = hdr_ && target.format == VK_FORMAT_R16G16B16A16_SFLOAT;
  {
    const uint32_t cap = n1_tree_end_frame(host->r);
    n1_tree_active_ = cap > 0;
    // Also 0 when a session ends: left at its last count, the game went on drawing its own scene for up to 30 more
    // frames (35-70 ms each on a UHD 620).
    if (state && (cap > 0 || state->capture_frames.load(std::memory_order_relaxed) > 0)) state->capture_frames.store(int(cap));
  }
  {
    const N1Stats& p = host->last;
    N1FrameNote& note = n1_note_;
    ++note.scenes;
    note.record_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
    note.late_pipelines += st.late_pipelines - p.late_pipelines;
    note.late_shaders += st.late_shaders - p.late_shaders;
    note.draws_no_pipe += uint32_t(st.draws_no_pipe - p.draws_no_pipe);
    note.fallback_draws += uint32_t(st.fallback_draws - p.fallback_draws);
    note.tree_capture |= n1_tree_active_;
    NoteLoads(host, st, note);
  }
  if (N1ViewLogOn()) {  // BOTS_N1_VIEWLOG: every n1 draw of a view, logged when its picture-relevant numbers change
    const uint64_t area_key = (uint64_t(uint32_t(t.x)) << 48) ^ (uint64_t(uint32_t(t.y)) << 32) ^ (uint64_t(t.w) << 16) ^ uint64_t(t.h);
    const uint64_t sig = (st.draws > 0) | (host->instances.empty() ? 0u : 2u) | (view_cam->seq == cam.seq ? 4u : 0u) |
                         (uint64_t(target.format) << 8) | (uint64_t(t.width) << 24) | (uint64_t(t.height) << 40) |
                         (host->scene.cam_seq >= cam.seq ? 8u : 0u);
    if (N1ViewLogGate(0x4000 ^ area_key, sig))
      REXLOG_INFO("viewlog: n1 draw view {} marker {} cam {} scene frame {} scene cam {} view cam {} (rect {:.0f},{:.0f} {:.0f}x{:.0f}) "
                  "area {},{} {}x{} target {}x{} fmt {} image {:p} view {:p} instances {} skel {} -> draws {} tris {} "
                  "(frames {}, fresh scenes {})",
                  view_index, cam.seq, cam.seq, host->scene.frame, host->scene.cam_seq, view_cam->seq, view_cam->rect[0],
                  view_cam->rect[1], view_cam->rect[2], view_cam->rect[3], t.x, t.y, t.w, t.h, t.width, t.height,
                  int(target.format), static_cast<const void*>(&target), reinterpret_cast<const void*>(t.view),
                  host->instances.size(), host->skeletal.size(), st.draws, st.triangles, host->frames, host->scenes);
  }
  host->frames++, host->draws += st.draws, host->triangles += st.triangles, host->last = st;
  if (InstrState* is = FindInstrState()) {  // test instrumentation (instr_state.h)
    constexpr auto r = std::memory_order_relaxed;
    is->n1_frames.fetch_add(1, r);
    is->n1_draws.store(st.draws, r), is->n1_instances.store(st.instances, r), is->n1_skipped.store(st.skipped, r);
    is->n1_particles.store(st.particle_sprites + st.particle_meshes, r);
    is->n1_particle_dropped.fetch_add(st.particle_dropped, r);
    is->n1_meshes_pending.store(st.meshes_pending, r), is->n1_loading.store(st.loading, r);
    is->n1_pipelines_live.store(uint32_t(st.pipelines_live), r), is->n1_shaders_live.store(uint32_t(st.shaders_live), r);
    is->n1_late_pipelines.store(uint32_t(st.late_pipelines), r), is->n1_late_shaders.store(uint32_t(st.late_shaders), r);
    is->n1_build_failures.store(uint32_t(st.build_failures), r);
    is->n1_partial_frames.store(uint32_t(st.partial_frames), r);
    is->n1_draws_no_pipe.store(uint64_t(st.draws_no_pipe), r), is->n1_fallback_draws.store(uint64_t(st.fallback_draws), r);
    is->n1_suspect_frames.store(st.suspect_frames, r);
    is->n1_suspect_draws.store(st.suspect_missing + st.suspect_default + st.suspect_skin_grey + st.suspect_skin_zero, r);
    const uint32_t us = uint32_t(std::chrono::duration<double, std::micro>(t2 - t1).count());
    if (us > is->n1_record_worst_us.load(r)) is->n1_record_worst_us.store(us, r);
  }
  ++n1_drawn_, n1_scene_frame_ = host->scene.frame, n1_marker_seq_ = cam.seq, n1_view_seq_ = view_cam->seq;
  n1_scene_cam_ = host->scene.cam_seq;
  host->host_ms += std::chrono::duration<double, std::milli>(t2 - t0).count();
  host->record_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
  {
    const double ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
    host->record_max_ms = std::max(host->record_max_ms, ms);
    host->record_over_20 += ms > 20.0;
  }
  host->build_ms += host->scene.build_ms;
  host->particles_ms += host->scene.particles_ms;
  {
    // B-248: one line per n1 frame that took over 12 ms on the render thread (the first 40), with what the lighting
    // feed and n1_record made of it, and one for the hand-over frame (the first one after n1_ready) whatever it took.
    const double ms = std::chrono::duration<double, std::milli>(t2 - t0).count();
    const bool ready = state && state->n1_ready.load(std::memory_order_relaxed);
    const bool handover = ready && !host->handover_logged;
    host->handover_logged |= ready;
    if ((ms > 12.0 || handover) && host->slow_logged < 40) {
      ++host->slow_logged;
      REXLOG_INFO("hybrid n1: {} frame {:.1f} ms (lighting feed {:.1f}, n1_record {:.1f}), scene {}, ready {}",
                  handover ? "hand-over" : "slow", ms,
                  host->feed_ms - feed_ms_before, std::chrono::duration<double, std::milli>(t2 - t1).count(),
                  host->scene.frame, state ? state->n1_ready.load(std::memory_order_relaxed) : 0u);
    }
  }
  const double secs = std::chrono::duration<double>(t2 - host->since).count();
  if (host->log_seconds > 0 && secs >= host->log_seconds) {
    const double n = double(host->frames);
    REXLOG_INFO("hybrid n1: {:.1f} s, {} frames ({} scenes): {} instances ({} skipped) -> {:.0f} draws, {:.0f}k tris "
                "per frame; render thread {:.3f} ms/frame ({:.3f} in n1_record), game thread walk {:.3f} ms; meshes "
                "{} ready {} pending {} missing, {} loading, {} textures ({} unsupported); skinned {} drawn {} culled {} "
                "skipped, {} meshes ready; {} shaders {} pipelines ({} draws waiting), feed {} lights {} envs ({} "
                "instances bound, {} handles), lighting {} updates, {:.3f} ms game / {:.3f} ms feed (totals; {} verified); particles {} emitters "
                "{} sprites {} meshes ({} dropped, {} skipped, {}/{} materials ready/failed), game thread {:.3f} ms; trees {} placements {} drawn "
                "({} assets ready, {} uncaptured, {} failed, {} captured this run)",
                secs, host->frames, host->scenes, st.instances, st.skipped, host->draws / n, host->triangles / n / 1000,
                host->host_ms / n, host->record_ms / n, host->build_ms / n, st.meshes_ready, st.meshes_pending,
                st.meshes_missing, st.loading, st.textures, st.textures_unsupported, st.skel_drawn, st.skel_culled,
                st.skel_skipped, st.skel_meshes_ready, st.shaders, st.pipelines, st.pipelines_pending, st.dyn_lights,
                st.light_envs, st.env_bound, st.env_handles, host->light_updates, host->lighting_ms, host->feed_ms, host->verified, st.particle_emitters,
                st.particle_sprites, st.particle_meshes, st.particle_dropped, st.particle_skipped,
                st.particle_mats_ready, st.particle_mats_failed, host->particles_ms / n, st.tree_placements, st.tree_instances,
                st.tree_assets_ready, st.tree_assets_uncaptured, st.tree_assets_failed, st.tree_captured);
    // One line a minute so a log shows at a glance whether textures failed to load (the reasons for the
    // first failures are on stderr, from n1/assetdb).
    // A few are normal (a disc texture in a format the renderer doesn't read); a warning when more than 1 in 20 failed.
    if (st.tex_load_failed * 20 > st.tex_load_ok + st.tex_load_failed)
      REXLOG_WARN("textures: {} loaded, {} failed", st.tex_load_ok, st.tex_load_failed);
    else if (st.tex_load_ok || st.tex_load_failed)
      REXLOG_INFO("textures: {} loaded, {} failed", st.tex_load_ok, st.tex_load_failed);
    if (st.decal_builds || st.decals)
      REXLOG_INFO("hybrid n1 decals: {} this frame -> {} pieces drawn, {} cached; {} built since start ({} tris), {:.3f} ms "
                  "this frame", st.decals, st.decal_draws, st.decal_cached, st.decal_builds, st.decal_triangles,
                  st.decal_build_ms);
    if (st.evict_boundaries)
      REXLOG_INFO("hybrid n1 evict: {} level changes, {} sweeps (last {:.1f} ms, worst {:.1f} ms); released {} meshes {} "
                  "skinned {} textures {} materials {} lights, {:.0f} MB of GPU buffers ({} textures held back, {} "
                  "CPU copies queued)", st.evict_boundaries, st.evict_sweeps, st.evict_last_ms, st.evict_max_ms,
                  st.meshes_freed, st.skin_meshes_freed, st.textures_freed, st.materials_freed, st.lights_freed,
                  double(st.bytes_freed) / 1048576.0, st.textures_kept, st.forgets_pending);
    if (st.suspect_frames)
      REXLOG_WARN("hybrid n1 suspect: {} frames drew something wrong so far: {} missing materials, {} default-look "
                  "materials, {} skinned sections on the grey stand-in, {} skinned meshes lit by an environment "
                  "with no light ({} lines written; BOTS_N1_SUSPECT=0 turns the detector off)",
                  st.suspect_frames, st.suspect_missing, st.suspect_default, st.suspect_skin_grey,
                  st.suspect_skin_zero, st.suspect_lines);
    if (st.repreload_levels)
      REXLOG_INFO("hybrid n1 repreload: {} level starts and reopened packages loaded given-back assets again, {} visit "
                  "requests", st.repreload_levels, st.repreload_requests);
    REXLOG_INFO("hybrid n1 compile: t={:.1f} s: built {}+{} shaders and {}+{} pipelines (startup+play), {} late "
                "shaders and {} late pipelines, {} failed; {:.1f} s in the driver (worst {:.0f} ms), spirv cache "
                "{}/{}; render thread: {} draws skipped, {} on the stand-in, {} partial frames, backlog {}; n1_record "
                "worst {:.1f} ms, {} frames over 20 ms",
                std::chrono::duration<double>(t2 - host->started).count(), st.shaders_startup, st.shaders_live,
                st.pipelines_startup, st.pipelines_live, st.late_shaders, st.late_pipelines, st.build_failures,
                double(st.pipeline_ms) / 1e3, double(st.pipeline_max_ms), st.spv_hits, st.spv_hits + st.spv_misses,
                st.draws_no_pipe, st.fallback_draws, st.partial_frames, st.compile_backlog, host->record_max_ms,
                host->record_over_20);
    REXLOG_INFO("hybrid n1 sync: {} frames: {} waited for their scene ({:.2f} ms each, {} timed out), {} drawn from an "
                "older scene", host->frames, host->waits, host->waits ? host->wait_ms / double(host->waits) : 0.0,
                host->wait_timeouts, host->drawn_behind);
    host->wait_ms = 0, host->waits = host->wait_timeouts = host->drawn_behind = 0;
    REXLOG_INFO("hybrid n1 loads: t={:.1f} s: lazy {} meshes {} materials {} lights {} skeletal {} particle {} tree; {} "
                "late skips; {} material variants; {} preload requests ({} packages, {} pending, {} scans running); {} applied in {:.1f} ms "
                "(worst {:.1f} ms); {:.1f} MB to the GPU, {} textures, {} meshes; {} copies waiting ({:.1f} MB staging)",
                std::chrono::duration<double>(t2 - host->started).count(), st.lazy_meshes, st.lazy_materials,
                st.lazy_lights, st.lazy_skel, st.lazy_particles, st.lazy_trees, st.late_skips, st.variant_materials, st.preload_requests,
                host->packages, st.preload_pending, st.preload_scanning, st.applied, double(st.apply_ms),
                double(st.apply_max_ms), double(st.upload_bytes) / 1048576.0, st.textures_added, st.meshes_added,
                st.copies_pending, double(st.staging_bytes) / 1048576.0);
    host->record_max_ms = 0, host->record_over_20 = 0;
    host->since = t2, host->frames = host->draws = host->triangles = host->scenes = 0;
    host->host_ms = host->record_ms = host->build_ms = host->feed_ms = host->lighting_ms = host->particles_ms = 0;
    host->light_updates = host->verified = 0;
  }
  return true;
}

// Dual render (BOTS_HYBRID_DUAL=1, the parity harness). The game draws its own scene as usual; the marker comes after
// it, so `target` holds the port's finished scene (post-processed, before the HUD). n1 then draws the same frame (the
// same feed and the marker's camera) into an offscreen image of the target's size and format, and on request both are
// copied out and written as PNG with a JSON sidecar. Both pictures are post-process output in the target's encoding
// (n1 resolves its linear RGBA16F scene through post and sRGB-encodes for a UNORM target, as the port does), so they
// compare directly. Environment:
//   BOTS_HYBRID_DUAL_RAMP    1 (default): pictures get the guest's display gamma ramp, like `shot`; 0: raw (pre-B-329)
//   BOTS_HYBRID_DUAL_DIR     where pictures go (default "dual"; must exist)
//   BOTS_HYBRID_DUAL_EVERY   also take a pair every <s> seconds (default 0: only on "hybrid dualshot <tag>")
//   BOTS_HYBRID_DUAL_SETTLE  frames n1 must have nothing loading or waiting (meshes, pipelines, particle materials)
//                            and the port no draw waiting on a pipeline, before a shot (default 30)
//   BOTS_HYBRID_DUAL_WAIT    seconds to wait for that before shooting anyway, marked "settled": false (default 30)
namespace {
uint32_t Crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
  static const auto table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  crc = ~crc;
  for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return ~crc;
}
// 8-bit RGB as PNG, uncompressed (stored deflate blocks): no image library in the build, and the harness converts or
// recompresses afterwards.
bool WritePng(const std::string& path, const std::vector<uint8_t>& rgb, uint32_t w, uint32_t h) {
  std::vector<uint8_t> raw;
  raw.reserve(size_t(w * 3 + 1) * h);
  for (uint32_t y = 0; y < h; ++y) {
    raw.push_back(0);
    raw.insert(raw.end(), rgb.begin() + size_t(y) * w * 3, rgb.begin() + size_t(y + 1) * w * 3);
  }
  std::vector<uint8_t> z{0x78, 0x01};
  uint32_t a = 1, b = 0;
  for (uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
  for (size_t at = 0; at < raw.size() || at == 0;) {
    const size_t n = std::min<size_t>(65535, raw.size() - at);
    z.push_back(at + n == raw.size() ? 1 : 0);
    z.push_back(uint8_t(n)), z.push_back(uint8_t(n >> 8)), z.push_back(uint8_t(~n)), z.push_back(uint8_t(~n >> 8));
    z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
    at += n;
    if (n == 0) break;
  }
  const uint32_t adler = (b << 16) | a;
  for (int k = 3; k >= 0; --k) z.push_back(uint8_t(adler >> (8 * k)));
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  auto chunk = [&](const char* type, const uint8_t* data, size_t n) {
    uint8_t head[8] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
    std::memcpy(head + 4, type, 4);
    std::fwrite(head, 1, 8, f);
    if (n) std::fwrite(data, 1, n, f);
    const uint32_t crc = Crc32(data, n, Crc32(head + 4, 4));
    const uint8_t tail[4] = {uint8_t(crc >> 24), uint8_t(crc >> 16), uint8_t(crc >> 8), uint8_t(crc)};
    std::fwrite(tail, 1, 4, f);
  };
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  std::fwrite(sig, 1, 8, f);
  const uint8_t ihdr[13] = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w),
                            uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h),
                            8, 2, 0, 0, 0};
  chunk("IHDR", ihdr, sizeof(ihdr));
  chunk("IDAT", z.data(), z.size());
  chunk("IEND", nullptr, 0);
  return std::fclose(f) == 0;
}
float HalfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h >> 15) << 31, exp = (h >> 10) & 0x1F, man = h & 0x3FF;
  uint32_t bits;
  if (exp == 0) {
    const float v = std::ldexp(float(man), -24);
    return sign ? -v : v;
  }
  bits = exp == 31 ? sign | 0x7F800000u | (man << 13) : sign | ((exp + 112) << 23) | (man << 13);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
// Bytes per texel of the formats a back buffer can have; 0: not supported.
uint32_t DualTexel(VkFormat f) {
  switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      return 8;
    default:
      return 0;
  }
}
void DualToRgb(VkFormat f, const uint8_t* src, size_t texels, std::vector<uint8_t>& rgb) {
  rgb.resize(texels * 3);
  auto byte = [](float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
  for (size_t i = 0; i < texels; ++i) {
    uint8_t* o = &rgb[i * 3];
    if (f == VK_FORMAT_R16G16B16A16_SFLOAT) {
      uint16_t h[4];
      std::memcpy(h, src + i * 8, 8);
      for (int k = 0; k < 3; ++k) o[k] = byte(HalfToFloat(h[k]));
      continue;
    }
    uint32_t p;
    std::memcpy(&p, src + i * 4, 4);
    if (f == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
      for (int k = 0; k < 3; ++k) o[k] = byte(float((p >> (10 * k)) & 0x3FF) / 1023.0f);
    } else {
      for (int k = 0; k < 3; ++k) o[k] = uint8_t(p >> (8 * k));
      if (f == VK_FORMAT_B8G8R8A8_UNORM) std::swap(o[0], o[2]);
    }
  }
}
std::string Floats(const float* v, size_t n) {
  std::string s = "[";
  for (size_t i = 0; i < n; ++i) s += (i ? "," : "") + std::to_string(v[i]);
  return s + "]";
}
struct DualState {
  void* image = nullptr;  // Renderer::Image, n1's offscreen target
  uint32_t seen = 0;      // dual_shots handled
  bool want = false;
  std::string tag;
  std::chrono::steady_clock::time_point asked, next_auto, start = std::chrono::steady_clock::now();
  uint32_t settled = 0;   // consecutive settled frames
  uint64_t port_pending = 0;
  uint32_t index = 0;
  double every = 0, wait = 30;
  uint32_t settle = 30;
  std::string dir;
  struct Pending {
    VkBuffer buffer[2] = {};
    VmaAllocation alloc[2] = {};
    void* map[2] = {};
    uint64_t serial = 0;
    uint32_t w = 0, h = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::string stem, json;
    struct Extra {  // B-313: the port's 128x128 god-rays mask and ray texture at the moment of the shot
      VkBuffer buffer = nullptr;
      VmaAllocation alloc = nullptr;
      void* map = nullptr;
      VkFormat format = VK_FORMAT_UNDEFINED;
      std::string name;
    };
    std::vector<Extra> extra;
  };
  std::vector<Pending> pending;
};
}  // namespace

bool Renderer::DrawSceneDual(Image& target, const HybridCamera& cam, const VkRect2D& area) {
  HybridState* state = FindHybridState();
  auto* d = static_cast<DualState*>(dual_);
  if (!d) {
    d = new DualState;
    dual_ = d;
    d->dir = EnvOr("BOTS_HYBRID_DUAL_DIR", "dual");
    d->every = std::atof(EnvOr("BOTS_HYBRID_DUAL_EVERY", "0"));
    d->wait = std::atof(EnvOr("BOTS_HYBRID_DUAL_WAIT", "30"));
    d->settle = uint32_t(std::atoi(EnvOr("BOTS_HYBRID_DUAL_SETTLE", "30")));
    d->next_auto = d->start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                  std::chrono::duration<double>(d->every));
    REXLOG_INFO("hybrid dual: port and n1 in one frame, pictures to {} (every {} s, settle {} frames, wait {} s)",
                d->dir, d->every, d->settle, d->wait);
  }
  const uint32_t texel = DualTexel(target.format);
  if (!texel) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      REXLOG_WARN("hybrid dual: no readback for target format {}", int(target.format));
    }
    return false;
  }
  auto* image = static_cast<Image*>(d->image);
  if (!image || image->width != target.width || image->height != target.height || image->format != target.format) {
    if (image) Retire(*image);  // destroyed once this submission completes
    else image = new Image, d->image = image;
    if (!CreateImage(*image, target.format, target.width, target.height, false, VK_IMAGE_VIEW_TYPE_2D, true)) {
      REXLOG_ERROR("hybrid dual: offscreen target {}x{} format {} failed", target.width, target.height,
                   int(target.format));
      delete image;
      d->image = nullptr;
      return false;
    }
  }
  if (!DrawSceneN1(*image, cam, area)) return false;
  auto* host = static_cast<N1Host*>(n1_host_);
  const N1Stats& st = host->last;

  // Finished readbacks: written once their submission has completed.
  uint64_t completed = stats_.flushes;
  for (const Submission& s : submissions_)
    if (s.pending) completed = std::min(completed, s.serial - 1);
  std::erase_if(d->pending, [&](DualState::Pending& p) {
    if (p.serial > completed) return false;
    std::vector<uint8_t> rgb;
    const char* names[2] = {".port.png", ".n1.png"};
    for (int k = 0; k < 2; ++k) {
      vmaInvalidateAllocation(allocator_, p.alloc[k], 0, VK_WHOLE_SIZE);
      DualToRgb(p.format, static_cast<const uint8_t*>(p.map[k]), size_t(p.w) * p.h, rgb);
      // B-329: `shot` shows the front buffer after Present's display gamma ramp; these copies are taken before it, so
      // they came out ~15 luma brighter. Map them the same way. BOTS_HYBRID_DUAL_RAMP=0 writes them raw.
      static const bool ramp_on = std::atoi(EnvOr("BOTS_HYBRID_DUAL_RAMP", "1")) != 0;
      if (ramp_on && have_present_ramp_) ApplyGammaRamp(rgb, present_ramp_);
      if (!WritePng(p.stem + names[k], rgb, p.w, p.h)) REXLOG_WARN("hybrid dual: can't write {}{}", p.stem, names[k]);
      vmaDestroyBuffer(allocator_, p.buffer[k], p.alloc[k]);
    }
    for (auto& e : p.extra) {
      vmaInvalidateAllocation(allocator_, e.alloc, 0, VK_WHOLE_SIZE);
      std::vector<uint8_t> g(128 * 128 * 3);
      for (size_t i = 0; i < 128 * 128; ++i) {
        const uint8_t* s = static_cast<const uint8_t*>(e.map);
        if (e.format == VK_FORMAT_R8_UNORM) g[i * 3] = g[i * 3 + 1] = g[i * 3 + 2] = s[i];
        else for (int k = 0; k < 3; ++k) g[i * 3 + k] = s[i * 4 + k];
      }
      WritePng(p.stem + e.name, g, 128, 128);
      vmaDestroyBuffer(allocator_, e.buffer, e.alloc);
    }
    if (FILE* f = std::fopen((p.stem + ".json").c_str(), "wb")) {
      std::fwrite(p.json.data(), 1, p.json.size(), f);
      std::fclose(f);
    }
    REXLOG_INFO("hybrid dual: wrote {}.{{port,n1}}.png", p.stem);
    return true;
  });

  // Requests: the console's, and the timer's.
  const auto now = std::chrono::steady_clock::now();
  const uint32_t shots = state->dual_shots.load(std::memory_order_acquire);
  if (shots != d->seen) {
    d->seen = shots, d->want = true, d->asked = now, d->tag = state->dual_tag;
  } else if (d->every > 0 && now >= d->next_auto && !d->want) {
    d->next_auto = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                             std::chrono::duration<double>(d->every));
    d->want = true, d->asked = now, d->tag = "auto";
  }
  // Settled: n1 has nothing still streaming or compiling, and the port drew everything (no draw skipped for a pipeline
  // still being made since the last frame).
  const bool port_complete = stats_.pending_draws == d->port_pending;
  d->port_pending = stats_.pending_draws;
  const bool quiet = st.meshes_pending == 0 && st.loading == 0 && st.pipelines_pending == 0 &&
                     st.particle_skipped == 0 && port_complete;
  d->settled = quiet ? d->settled + 1 : 0;
  const double waited = std::chrono::duration<double>(now - d->asked).count();
  if (!d->want || (d->settled < d->settle && waited < d->wait)) return true;
  d->want = false;

  DualState::Pending p;
  p.w = area.extent.width, p.h = area.extent.height, p.format = target.format;
  p.serial = stats_.flushes + 1;
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = VkDeviceSize(p.w) * p.h * texel;
  info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VmaAllocationCreateInfo alloc{};
  alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
  alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
  for (int k = 0; k < 2; ++k) {
    VmaAllocationInfo mapped{};
    if (vmaCreateBuffer(allocator_, &info, &alloc, &p.buffer[k], &p.alloc[k], &mapped) != VK_SUCCESS) {
      if (k) vmaDestroyBuffer(allocator_, p.buffer[0], p.alloc[0]);
      REXLOG_ERROR("hybrid dual: readback buffer failed");
      return true;
    }
    p.map[k] = mapped.pMappedData;
  }
  BeginCommands(kGpuOther);
  EndRendering("hybrid dual readback");
  Barrier();  // the port's scene and n1's are both written by now
  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageOffset = {area.offset.x, area.offset.y, 0};
  region.imageExtent = {p.w, p.h, 1};
  vk_.vkCmdCopyImageToBuffer(cmd_, target.image, VK_IMAGE_LAYOUT_GENERAL, p.buffer[0], 1, &region);
  vk_.vkCmdCopyImageToBuffer(cmd_, image->image, VK_IMAGE_LAYOUT_GENERAL, p.buffer[1], 1, &region);
  // B-313: the port's god-rays mask (8-bit) and ray texture (8888), 128x128 each, from its latest resolves.
  for (Image* g : {god_mask_, god_rays_}) {
    if (!g || g->width != 128 || g->height != 128 || (g->format != VK_FORMAT_R8_UNORM && g->format != VK_FORMAT_R8G8B8A8_UNORM)) continue;
    DualState::Pending::Extra e;
    VkBufferCreateInfo xi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    xi.size = 128 * 128 * (g->format == VK_FORMAT_R8_UNORM ? 1 : 4);
    xi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationInfo xm{};
    if (vmaCreateBuffer(allocator_, &xi, &alloc, &e.buffer, &e.alloc, &xm) != VK_SUCCESS) continue;
    e.map = xm.pMappedData, e.format = g->format;
    e.name = g->format == VK_FORMAT_R8_UNORM ? ".port-mask.png" : ".port-rays.png";
    VkBufferImageCopy xr{};
    xr.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    xr.imageExtent = {128, 128, 1};
    vk_.vkCmdCopyImageToBuffer(cmd_, g->image, VK_IMAGE_LAYOUT_GENERAL, e.buffer, 1, &xr);
    p.extra.push_back(e);
  }
  Barrier();  // before the HUD draws over the target

  char stem[64];
  std::snprintf(stem, sizeof(stem), "%04u-", d->index++);
  p.stem = d->dir + "/" + stem + d->tag;
  const double t = std::chrono::duration<double>(now - d->start).count();
  std::string& j = p.json;
  j = "{\"tag\":\"" + d->tag + "\",\"index\":" + std::to_string(d->index - 1) + ",\"wall\":" + std::to_string(t) +
      ",\"waited\":" + std::to_string(waited) + ",\"settled\":" + (d->settled >= d->settle ? "true" : "false") +
      ",\"seq\":" + std::to_string(cam.seq) + ",\"scene_frame\":" + std::to_string(host->scene.frame) + ",\"scene_cam_seq\":" + std::to_string(host->cam_seq) +
      ",\"world_time\":" + std::to_string(cam.time) + ",\"fade\":" + std::to_string(cam.fade_amount) +
      ",\"camera\":{\"view\":" + Floats(cam.view, 16) +
      ",\"proj\":" + Floats(cam.proj, 16) + ",\"location\":" + Floats(cam.location, 3) +
      ",\"rotation\":[" + std::to_string(cam.rotation[0]) + "," + std::to_string(cam.rotation[1]) + "," +
      std::to_string(cam.rotation[2]) + "],\"fov\":" + std::to_string(cam.fov) + ",\"rect\":" + Floats(cam.rect, 4) +
      "},\"target\":{\"width\":" + std::to_string(target.width) + ",\"height\":" + std::to_string(target.height) +
      ",\"format\":" + std::to_string(int(target.format)) + ",\"area\":[" + std::to_string(area.offset.x) + "," +
      std::to_string(area.offset.y) + "," + std::to_string(p.w) + "," + std::to_string(p.h) + "]},\"n1\":{" +
      "\"instances\":" + std::to_string(st.instances) + ",\"draws\":" + std::to_string(st.draws) +
      ",\"triangles\":" + std::to_string(st.triangles) + ",\"meshes_ready\":" + std::to_string(st.meshes_ready) +
      ",\"meshes_pending\":" + std::to_string(st.meshes_pending) +
      ",\"meshes_missing\":" + std::to_string(st.meshes_missing) + ",\"loading\":" + std::to_string(st.loading) +
      ",\"textures_unsupported\":" + std::to_string(st.textures_unsupported) +
      ",\"suspect_frames\":" + std::to_string(st.suspect_frames) +
      ",\"skel_drawn\":" + std::to_string(st.skel_drawn) + ",\"skel_culled\":" + std::to_string(st.skel_culled) +
      ",\"skel_skipped\":" + std::to_string(st.skel_skipped) +
      ",\"skel_meshes_ready\":" + std::to_string(st.skel_meshes_ready) + ",\"culled\":" + std::to_string(st.culled) +
      ",\"pipelines_pending\":" + std::to_string(st.pipelines_pending) +
      ",\"light_envs\":" + std::to_string(st.light_envs) + ",\"dyn_lights\":" + std::to_string(st.dyn_lights) +
      ",\"particle_emitters\":" + std::to_string(st.particle_emitters) +
      ",\"particle_sprites\":" + std::to_string(st.particle_sprites) +
      ",\"particle_skipped\":" + std::to_string(st.particle_skipped) +
      ",\"scene_instances\":" + std::to_string(host->scene.instances.size()) +
      ",\"scene_skeletal\":" + std::to_string(host->scene.skeletal.size()) +
      ",\"scene_emitters\":" + std::to_string(host->scene.emitters.size()) + "}}\n";
  d->pending.push_back(std::move(p));
  return true;
}
#endif

#ifdef BOTS_N1FFI
// BOTS_N1_DAMAGE_DUMP=<dir>: write the damage readbacks as they come back from the GPU, host bytes R, G, B, A as stored
// (no swizzle), as <dir>/damage-<n>-<w>x<h>-s<swizzle octal>.rgba (at most 400, only ones that are not all one color).
void Renderer::DumpDamage(const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t swizzle) {
  static const char* dir = std::getenv("BOTS_N1_DAMAGE_DUMP");
  static int dumped = 0;
  if (!dir || !*dir || dumped >= 400) return;
  const size_t bytes = size_t(w) * h * 4;
  bool flat = true;
  for (size_t i = 4; i < bytes && flat; i += 4) flat = std::memcmp(rgba, rgba + i, 4) == 0;
  if (flat) return;
  char path[512];
  std::snprintf(path, sizeof(path), "%s/damage-%03d-%ux%u-s%o.rgba", dir, dumped++, w, h, swizzle);
  if (FILE* f = std::fopen(path, "wb")) {
    std::fwrite(rgba, 1, bytes, f);
    std::fclose(f);
  }
}

// B-292: the game's damage-indicator capture (the HUD's DamageEffectTexture, a small render texture) is read back
// without waiting: a copy into a host buffer at the marker, collected once its submission has completed.
void Renderer::CaptureDamageTarget() {
  if (!ok_) return;
  ++damage_captures_;
  const auto it = texture_at_.find(damage_address_);
  Image* image = it == texture_at_.end() ? nullptr : it->second;
  if (damage_captures_ <= 3 || (!image && damage_captures_ % 600 == 0)) {
    REXLOG_INFO("hybrid n1: damage capture {}: resolve {:08X} -> {} ({}x{} format {} swapped {} fetch swizzle {:o})", damage_captures_,
                damage_address_, image ? "image" : "none", image ? image->width : 0, image ? image->height : 0,
                image ? int(image->format) : 0, image ? int(image->swapped) : 0, damage_swizzle_);
  }
  if (!image || image->format != VK_FORMAT_R8G8B8A8_UNORM || image->width > 1536 || image->height > 1536) return;
  if (damage_reads_.size() >= 3) return;  // the GPU is behind; the next capture comes soon
  DamageRead r;
  r.w = image->width, r.h = image->height;
  // Until a draw of the game's own renderer has sampled the texture (it never does when n1 is ready before the first
  // gameplay frame, the usual case with warm caches), the swizzle is the one every such draw has shown: the damage
  // material's fetch (BGRA) undoes the swapping resolve, so it reads the host channels as they are (3210). Guessing a
  // red/blue swap here fed the picture's red channel to the ramp index: opaque red marks and a red screen at low
  // health. BOTS_N1_DAMAGE_SWAP_GUESS=1 restores that guess.
  static const bool swap_guess = [] {
    const char* v = std::getenv("BOTS_N1_DAMAGE_SWAP_GUESS");
    return v && std::atoi(v) != 0;
  }();
  r.swizzle = damage_swizzle_ ? damage_swizzle_
              : swap_guess && image->swapped ? (2u | (1u << 3) | (0u << 6) | (3u << 9))
                                             : 0x688u;
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = VkDeviceSize(r.w) * r.h * 4;
  info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VmaAllocationCreateInfo alloc{};
  alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
  alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
  VmaAllocationInfo mapped{};
  if (vmaCreateBuffer(allocator_, &info, &alloc, &r.buffer, &r.alloc, &mapped) != VK_SUCCESS) return;
  r.map = mapped.pMappedData;
  r.serial = stats_.flushes + 1;
  BeginCommands(kGpuOther);
  EndRendering("damage readback");
  Barrier();  // the capture's resolve has written the image
  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {r.w, r.h, 1};
  vk_.vkCmdCopyImageToBuffer(cmd_, image->image, VK_IMAGE_LAYOUT_GENERAL, r.buffer, 1, &region);
  Barrier();
  damage_reads_.push_back(r);
}

void Renderer::PumpDamage(void* n1_host, uint64_t completed) {
  if (damage_reads_.empty()) return;
  auto* host = static_cast<N1Host*>(n1_host);
  const DamageRead* newest = nullptr;
  std::vector<uint8_t> bgra;
  uint32_t w = 0, h = 0;
  bool content = false;
  uint32_t blue_max = 0, used_swizzle = 0;
  std::erase_if(damage_reads_, [&](DamageRead& r) {
    if (r.serial > completed) return false;
    vmaInvalidateAllocation(allocator_, r.alloc, 0, VK_WHOLE_SIZE);
    // Host bytes are R, G, B, A of the host image; after a swapping resolve the guest's red is host blue and the other
    // way round. n1 wants B, G, R, A in the guest's channels.
    const auto* src = static_cast<const uint8_t*>(r.map);
    const size_t n = size_t(r.w) * r.h;
    DumpDamage(src, r.w, r.h, r.swizzle);
    bgra.resize(n * 4);
    blue_max = 0;
    for (size_t i = 0; i < n; ++i) {
      const uint8_t* p = src + 4 * i;
      // Channel k of the picture the damage material's fetch sees: the host channel its swizzle names (4: zero, 5: one).
      auto ch = [&](int k) -> uint8_t {
        const uint32_t c = (r.swizzle >> (3 * k)) & 7;
        return c < 4 ? p[c] : c == 4 ? 0 : 255;
      };
      const uint8_t guest_r = ch(0), guest_g = ch(1), guest_b = ch(2), guest_a = ch(3);
      bgra[4 * i + 0] = guest_b, bgra[4 * i + 1] = guest_g, bgra[4 * i + 2] = guest_r, bgra[4 * i + 3] = guest_a;
      blue_max = std::max<uint32_t>(blue_max, guest_b);
    }
    w = r.w, h = r.h, used_swizzle = r.swizzle;
    content = blue_max > 2;
    newest = &r;
    vmaDestroyBuffer(allocator_, r.buffer, r.alloc);
    return true;
  });
  if (!newest && !w) return;
  if (content) {
    if (damage_held_ != bgra) {
      n1_set_damage_tex(host->r, bgra.data(), w, h);
      if (damage_held_.empty() && ++damage_shown_ <= 20)
        REXLOG_INFO("hybrid n1: damage picture {}x{} on (blue max {}, swizzle {:o}, seen {:o})", w, h, blue_max, used_swizzle,
                    damage_swizzle_);
      damage_held_ = std::move(bgra);
    }
  } else if (!damage_held_.empty()) {
    n1_set_damage_tex(host->r, nullptr, 0, 0);
    damage_held_.clear();
    if (damage_shown_ <= 20) REXLOG_INFO("hybrid n1: damage picture off");
  }
}

#endif

#ifndef BOTS_N1FFI
void* Renderer::EnsureN1(VkFormat) { return nullptr; }
void Renderer::CaptureDamageTarget() {}
void Renderer::PumpDamage(void*, uint64_t) {}
void Renderer::PumpN1Warmup() {}
void Renderer::PumpN1Uploads() {}
void Renderer::PrepareSceneN1() {}
void Renderer::HoldN1Preload(void*, bool) {}
double Renderer::n1_seconds_since_resume() const { return -1; }
#endif

void Renderer::NoteGraphics(uint32_t internal_w, uint32_t internal_h) {
  if (graphics_checks_++ % 30 != 0) return;  // the line only changes with a setting or the window: twice a second is plenty
  using rex::cvar::GetFlagByName;
  using rex::cvar::Query;
  bots::diag::GraphicsApplied g;
  HybridState* hs = FindHybridState();
  g.renderer_setting = GetFlagByName("renderer");
  g.n1_active = hs && hs->fill.load(std::memory_order_relaxed) == 4;
  g.split_forced = !g.n1_active && hs && hs->split_forced.load(std::memory_order_relaxed) != 0;
  g.render_scale_setting = GetFlagByName("render_scale");
  if (const char* env = std::getenv("BOTS_GFX_RENDER_SCALE"); env && *env) g.render_scale_env = env;
  g.scale = scale_;
  g.internal_w = internal_w, g.internal_h = internal_h;
  if (hs && hs->window_w.load(std::memory_order_relaxed)) {
    g.window_known = true;
    g.window_w = hs->window_w.load(std::memory_order_relaxed), g.window_h = hs->window_h.load(std::memory_order_relaxed);
  }
  g.guest_height = internal_h && scale_ > 0.0f ? uint32_t(float(internal_h) / scale_ + 0.5f) : 720;
  g.aspect_setting = GetFlagByName("aspect_ratio");
  g.fov_offset_setting = std::clamp(Query<double>("fov_offset"), 0.0, 40.0);
  g.anti_aliasing_setting = GetFlagByName("anti_aliasing");
  g.anisotropic_filtering = Query<int32_t>("anisotropic_filtering");
  g.sharpening_setting = Query<double>("sharpening");
  g.msaa_setting = GetFlagByName("msaa");
  g.msaa_started = msaa_started_.empty() ? g.msaa_setting : msaa_started_;
  g.msaa_per_sample_unavailable = msaa_per_sample_unavailable_;
  g.weapon_kick_setting = Query<double>("weapon_kick");
  g.ambient_occlusion_setting = Query<bool>("ambient_occlusion");
  g.ambient_occlusion_strength = std::clamp(Query<double>("ambient_occlusion_strength"), 0.0, 6.0);
  g.high_character_shadows = Query<bool>("high_character_shadows");
  g.vertex_specular = Query<bool>("vertex_specular");
  g.bloom = Query<bool>("bloom");
  g.depth_of_field = Query<bool>("depth_of_field");
  g.god_rays = bots::setup::GodRaysOn(GetFlagByName("god_rays"));
  g.framerate_limit = Query<uint32_t>("framerate_limit");
  g.present_vsync = Query<bool>("present_vsync");
  for (const char* cvar : {"vulkan_allow_present_mode_immediate", "vulkan_allow_present_mode_mailbox",
                           "vulkan_allow_present_mode_fifo_relaxed"}) {
    const auto source = rex::cvar::GetFlagSource(cvar);
    g.present_mode_from_launch |= source == rex::cvar::Source::kEnvironment || source == rex::cvar::Source::kCommandLine;
  }
  g.fps_counter = Query<bool>("fps_counter");
  g.pause_blur_setting = Query<bool>("pause_blur");
  g.distortion = Query<bool>("distortion");
  g.fullscreen = g.window_known ? hs->window_fullscreen.load(std::memory_order_relaxed) : Query<bool>("fullscreen");
  g.motion_blur = ParseMotionBlur(rex::cvar::GetFlagByName("motion_blur"));
  g.pre1_occlusion = GetFlagByName("pre1_occlusion");
  g.n1_split_shaders = GetFlagByName("n1_split_shaders");
  g.hdr_requested = hs ? hs->hdr_requested.load(std::memory_order_relaxed) : Query<bool>("vulkan_hdr");
  g.hdr_active = hdr_;
  g.hdr_paper_white = std::clamp(Query<double>("vulkan_hdr_paper_white"), 80.0, 500.0);
  g.hdr_peak = std::max(std::clamp(Query<double>("vulkan_hdr_peak"), 200.0, 10000.0), g.hdr_paper_white);
  g.hdr_ui_white = std::clamp(Query<double>("vulkan_hdr_ui_white"), 40.0, 500.0);
  g.hdr_exposure = std::clamp(Query<double>("vulkan_hdr_exposure"), -4.0, 4.0);
  g.hdr_middle_gray = std::clamp(Query<double>("vulkan_hdr_middle_gray"), 0.05, 0.5);
  g.hdr_contrast = std::clamp(Query<double>("vulkan_hdr_contrast"), 0.25, 2.0);
  g.hdr_highlights = std::clamp(Query<double>("vulkan_hdr_highlights"), 0.25, 2.0);
  g.hdr_shadows = std::clamp(Query<double>("vulkan_hdr_shadows"), 0.25, 2.0);
  g.hdr_saturation = std::clamp(Query<double>("vulkan_hdr_saturation"), 0.25, 2.0);
#ifdef BOTS_N1FFI
  if (auto* host = static_cast<N1Host*>(n1_host_); host && host->r) {
    N1Applied applied{};
    if (n1_applied(host->r, &applied) == 0 && applied.valid) {
      g.n1_reported = true;
      g.n1_aa_mode = applied.aa_mode;
      g.anisotropic_filtering = applied.anisotropic_filtering;
      g.n1_sharpen = double(applied.sharpen);
      N1SplitEntries split{};
      if (n1_split_entries(&split) == 0 && split.valid)
        g.n1_split_reported = true, g.n1_split_active = split.active != 0, g.n1_split_auto_on = split.auto_on != 0;
      g.n1_ao_active = applied.ao_active != 0;
      g.n1_ao_failed = applied.ao_failed != 0;
      g.n1_pause_blur = applied.pause_blur != 0;
      if (applied.render_w && applied.render_h) g.internal_w = applied.render_w, g.internal_h = applied.render_h;
    }
  }
#endif
  const std::string line = bots::diag::FormatGraphicsSummary(g);
  const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  if (!graphics_gate_.ShouldLog(line, now)) return;
  REXLOG_INFO("{}", line);
  if (hs)
    if (auto sink = hs->graphics_summary.load(std::memory_order_acquire)) sink(line.c_str());
}

void Renderer::DestroySceneFill() {
  DestroyBurst();
#ifdef BOTS_N1FFI
  if (auto* d = static_cast<DualState*>(dual_)) {
    for (auto& p : d->pending)  // after Finish: never written
      for (int k = 0; k < 2; ++k) vmaDestroyBuffer(allocator_, p.buffer[k], p.alloc[k]);
    if (auto* image = static_cast<Image*>(d->image)) DestroyImage(*image), delete image;
    delete d;
    dual_ = nullptr;
  }
  if (auto* host = static_cast<N1Host*>(n1_host_)) {
    if (host->r) n1_destroy(host->r);  // after Finish: the GPU is idle
    delete host;
    n1_host_ = nullptr;
  }
#endif
  const VkDevice dev = device_->device();
  for (auto& [k, pipeline] : fill_pipelines_) vk_.vkDestroyPipeline(dev, pipeline, nullptr);
  for (VkShaderModule module : fill_modules_) vk_.vkDestroyShaderModule(dev, module, nullptr);
  if (fill_layout_) vk_.vkDestroyPipelineLayout(dev, fill_layout_, nullptr);
  fill_pipelines_.clear(), fill_modules_.clear(), fill_layout_ = VK_NULL_HANDLE;
}

bool Renderer::DrawSceneFill(Image& target) {
  const uint32_t seq = scene_fill_seq_;
  scene_fill_seq_ = 0;
  HybridState* state = FindHybridState();
  if (!state) return false;
  const uint32_t mode = state->fill.load(std::memory_order_relaxed);
  const HybridCamera& cam = state->cameras[seq % HybridState::kCameras];
  // B-210 diagnostics (BOTS_HYBRID_DROP_LOG=<n>): log the first n markers that draw no scene, and why.
  static int drop_log = [] { const char* v = std::getenv("BOTS_HYBRID_DROP_LOG"); return v ? std::atoi(v) : 0; }();
  auto dropped = [&](const char* why) {
    if (N1ViewLogOn() && N1ViewLogGate(0x5000 ^ uint64_t(why[0]) ^ (uint64_t(why[1]) << 8), 0))
      REXLOG_INFO("viewlog: marker {} drew no scene: {} (cam seq {}, rect {:.0f},{:.0f} {:.0f}x{:.0f}, target {}x{})", seq, why,
                  cam.seq, cam.rect[0], cam.rect[1], cam.rect[2], cam.rect[3], target.width, target.height);
    if (drop_log > 0) {
      --drop_log;
      REXLOG_INFO("hybrid fill: marker {} drew no scene: {} (cam seq {}, rect {},{} {}x{}, target {}x{})", seq, why,
                  cam.seq, cam.rect[0], cam.rect[1], cam.rect[2], cam.rect[3], target.width, target.height);
    }
    return false;
  };
  if (!mode || cam.seq != seq) return dropped("camera overwritten");  // the game ran 64 frames ahead
  // The view rectangle in host pixels; a target smaller than it isn't the back buffer.
  const uint32_t x0 = Host(uint32_t(cam.rect[0])), y0 = Host(uint32_t(cam.rect[1]));
  const uint32_t x1 = Host(uint32_t(cam.rect[0] + cam.rect[2])), y1 = Host(uint32_t(cam.rect[1] + cam.rect[3]));
  if (x1 <= x0 || y1 <= y0 || target.width < x1 || target.height < y1) {
    // B-210: not the back buffer. While a level fades in, the first draws after the skipped scene go to a small target
    // (the loading movie's last frames); dropping the marker there left ~0.5 s of black where the original fades the
    // level in. Keep it for the next draw that fits, unless the next frame's marker replaces it first
    // (BOTS_HYBRID_FILL_KEEP=0: the old drop).
    static const bool keep = [] { const char* v = std::getenv("BOTS_HYBRID_FILL_KEEP"); return !v || std::atoi(v) != 0; }();
    if (keep && x1 > x0 && y1 > y0) scene_fill_seq_ = seq;
    return dropped("target smaller than the view");
  }

  const VkRect2D area{{int32_t(x0), int32_t(y0)}, {x1 - x0, y1 - y0}};
  if (mode == 4) {
#ifdef BOTS_N1FFI
    if (state->dual.load(std::memory_order_relaxed)) {
      if (!DrawSceneDual(target, cam, area)) return false;
      state->fills_drawn.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    if (!DrawSceneN1(target, cam, area)) return dropped("n1 declined");
    // Split-screen: the family's other views, each into its own half of the same target (hybrid.cpp publishes them).
    for (uint32_t v = 1; v < cam.views && v <= uint32_t(HybridState::kExtraViews); ++v) {
      const HybridCamera& cv = state->cameras_extra[seq % HybridState::kCameras][v - 1];
      if (cv.seq != seq) break;
      const uint32_t vx0 = Host(uint32_t(cv.rect[0])), vy0 = Host(uint32_t(cv.rect[1]));
      const uint32_t vx1 = Host(uint32_t(cv.rect[0] + cv.rect[2])), vy1 = Host(uint32_t(cv.rect[1] + cv.rect[3]));
      if (vx1 <= vx0 || vy1 <= vy0 || target.width < vx1 || target.height < vy1) {
        dropped("extra view outside the target");
        continue;
      }
      const VkRect2D varea{{int32_t(vx0), int32_t(vy0)}, {vx1 - vx0, vy1 - vy0}};
      if (!DrawSceneN1(target, cv, varea, v)) dropped("n1 declined the extra view");
    }
    state->fills_drawn.fetch_add(1, std::memory_order_relaxed);
    return true;
#else
    return false;
#endif
  }
  BeginCommands(kGpuDraw);
  EndRendering("hybrid fill");
  Image* const write_image = &target;
  Access({}, {&write_image, 1});
  if (mode == 1) {
    // A clear inside a one-attachment pass (vkCmdClearAttachments): the simplest stand-in.
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = target.view;
    color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = area;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    BeginRendering(rendering, "hybrid fill (clear)");
    VkClearAttachment clear{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
    clear.clearValue.color = {{0.10f, 0.35f, 0.55f, 1.0f}};
    const VkClearRect rect{area, 0, 1};
    vk_.vkCmdClearAttachments(cmd_, 1, &clear, 1, &rect);
    vk_.vkCmdEndRendering(cmd_);
    target.Use(x1, y1);
    state->fills_drawn.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  if (!fill_layout_) {
    const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FillConstants)};
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (vk_.vkCreatePipelineLayout(device_->device(), &layout_info, nullptr, &fill_layout_) != VK_SUCCESS) return false;
  }
  VkPipeline& pipeline = fill_pipelines_[{mode, target.format}];
  if (!pipeline) {
    const VkShaderModule fs =
        CreateShaderModule(EShLangFragment, "#version 450\n#define MODE " + std::to_string(mode) + "\n" + kFillShader);
    if (!fs) return false;
    fill_modules_.push_back(fs);
    pipeline = FullscreenPipeline(fs, target.format, fill_layout_);
    if (!pipeline) return false;
  }
  VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  color.imageView = target.view;
  color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
  rendering.renderArea = area;
  rendering.layerCount = 1;
  rendering.colorAttachmentCount = 1;
  rendering.pColorAttachments = &color;
  BeginRendering(rendering, "hybrid fill");
  if (gpu_timing_) GpuLabel(kGpuDraw, "hybrid fill " + std::to_string(mode));
  vk_.vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  bound_pipeline_ = pipeline;
  dynamic_valid_ = false;
  const VkViewport vp{float(x0), float(y0), float(x1 - x0), float(y1 - y0), 0.0f, 1.0f};
  vk_.vkCmdSetViewport(cmd_, 0, 1, &vp);
  vk_.vkCmdSetScissor(cmd_, 0, 1, &area);
  FillConstants constants{};
  std::memcpy(constants.inv_view_proj, cam.inv_view_proj, sizeof(constants.inv_view_proj));
  constants.rect[0] = float(x0), constants.rect[1] = float(y0);
  constants.rect[2] = float(x1 - x0), constants.rect[3] = float(y1 - y0);
  // The grid's plane: BOTS_HYBRID_GROUND_Z (world Z), else 2 m below the first camera drawn for, then fixed in the
  // world so it can be checked against the game's ground as the camera moves.
  static const float ground_z = [&] {
    const char* v = std::getenv("BOTS_HYBRID_GROUND_Z");
    return v && *v ? float(std::atof(v)) : cam.location[2] - 200.0f;
  }();
  constants.origin[0] = cam.location[0], constants.origin[1] = cam.location[1], constants.origin[2] = cam.location[2];
  constants.origin[3] = ground_z;
  vk_.vkCmdPushConstants(cmd_, fill_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), &constants);
  vk_.vkCmdDraw(cmd_, 3, 1, 0, 0);
  vk_.vkCmdEndRendering(cmd_);
  target.Use(x1, y1);
  state->fills_drawn.fetch_add(1, std::memory_order_relaxed);
  return true;
}

}  // namespace bots::gfx::vk
