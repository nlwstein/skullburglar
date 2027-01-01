// Hybrid renderer research spike: where a separate renderer for the 3D scene plugs into UE3, and what turning the
// game's own scene rendering off saves. Off unless asked for (BOTS_HYBRID_* below, or the "hybrid" console command).
//
// The insertion point, found by structure (names are compiled out of this build):
//   sub_825D4408  UGameViewportClient::Draw (strings "CanvasObject", "ScreenShot", "MovieFrame"). Builds the view
//                 family on its stack, one FSceneView per local player (the CalcSceneView loop over GamePlayers),
//                 then, unless the viewport client's world rendering is disabled (+0x6C, mask 0x10000000), calls:
//   sub_82BB3230  BeginRenderingViewFamily(FCanvas*, FSceneViewFamily*) (game thread). Flushes the canvas, builds
//                 an FSceneRenderer (0x110 bytes, ctor sub_82BB2A70) and enqueues FDrawSceneCommand (vtable
//                 0x82112D18, DescribeCommand sub_82BA3510 returns L"FDrawSceneCommand"), or with no scene
//                 FDrawSceneCommandPP (0x82112D24, post-process only); without a rendering thread it runs inline.
//   sub_82BB3128  RenderViewFamily_RenderThread(FSceneRenderer*) (render thread, FDrawSceneCommand::Execute
//                 sub_82BB3208): picks hit-proxy / special paths by show flags, else calls
//   sub_82BB1E78  FSceneRenderer::Render(): the whole 3D frame (visibility, occlusion queries, depth, base pass,
//                 lights, shadows, translucency, post process) up to the final pass that writes the back buffer.
//                 Then the renderer is destroyed (sub_82BB2F70) and freed.
// Everything the viewport client draws after BeginRenderingViewFamily (HUD, UI scenes, subtitles) goes through the
// canvas and separate render commands, so skipping Render() leaves them drawing as before.
//
// FSceneViewFamily (this build): +0x00 Views (TArray<const FSceneView*>: data, count, max), +0x0C RenderTarget,
// +0x10 Scene, +0x14 ShowFlags (64-bit), +0x1C CurrentWorldTime, +0x20 DeltaWorldTime (floats). FSceneRenderer keeps a
// copy of the family at +0x04 (its +0x18 show-flag test and sub_82BB1958's +0x20 time load are family +0x14 / +0x1C).
// FSceneView: see kViewMatrix below.
//
// Environment (all optional):
//   BOTS_HYBRID_SUPPRESS=1   don't render the 3D scene (FSceneRenderer::Render skipped); HUD, menus, movies stay
//                        =2  the same, but keep Render's visibility pass (LastRenderTime stays current)
//   BOTS_HYBRID_AB_MODE=1|2  the suppression BOTS_HYBRID_AB toggles to (default 1)
//   BOTS_HYBRID_FILL=0..3    at the scene's place in the GPU stream the renderer draws: nothing / a test colour / a
//                            world-space test grid from the frame's camera / (scene not suppressed) the grid's lines
//                            over the game's own scene (needs the native renderer; src/gfx/vk/hybrid_fill.cpp)
//   BOTS_HYBRID_AB=<s>       toggle suppression every <s> seconds (interleaved A/B in one run)
//   BOTS_HYBRID_CAMERA=<n>   log the camera (N2's JSON shape) every <n> frames
//   BOTS_HYBRID_DUAL=1       parity harness: the game draws its scene as usual (no suppression, no A/B) and n1 (fill
//                            4) draws the same frame offscreen; pictures of both on request (hybrid_fill.cpp)
// Console (BOTS_EXEC): "hybrid suppress 0|1|2", "hybrid fill 0..3", "hybrid camera", "hybrid dumpview",
// "hybrid dualshot <tag>" (one port + n1 pair under BOTS_HYBRID_DUAL), "hybrid n1variant <k>", "hybrid n1debug <bits>".
//
// Mode 2 also hooks sub_82D3E358, UE3's GetQueryResult(query, out, bWait): with the drawing skipped no occlusion
// query is ever issued, so InitViews' waits would never return. It answers "visible" there and for two real frames
// after mode 2 ends.
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <thread>

#include <time.h>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "disc_error.h"
#include "hybrid_state.h"
#include "renderer_choice.h"
#include "counterkill_port.h"
#include "scene_feed.h"

extern "C" void __imp__sub_82BB3230(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void __imp__sub_82BB3128(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void __imp__sub_82BB1E78(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void __imp__sub_82C6D220(PPCContext& __restrict ctx, uint8_t* base);  // FMeshLightingDrawingPolicyFactory::AddStaticMesh
extern "C" void __imp__sub_82BCEB18(PPCContext& __restrict ctx, uint8_t* base);  // FStaticMesh::RemoveFromDrawLists
extern "C" void __imp__sub_82BCDEA8(PPCContext& __restrict ctx, uint8_t* base);  // FLightPrimitiveInteraction constructor
extern "C" void __imp__sub_82BCE128(PPCContext& __restrict ctx, uint8_t* base);  // FLightPrimitiveInteraction destructor
extern "C" void sub_82BAD738(PPCContext& __restrict ctx, uint8_t* base);  // FSceneRenderer::InitViews
extern "C" void sub_82BB1958(PPCContext& __restrict ctx, uint8_t* base);  // per visible primitive: LastRenderTime
extern "C" void sub_8231FA50(PPCContext& __restrict ctx, uint8_t* base);  // D3D: make ring space, returns ring ptr
extern "C" void __imp__sub_82D3E358(PPCContext& __restrict ctx, uint8_t* base);  // GetQueryResult(q, out, bWait)
extern "C" void __imp__sub_82C6ADB8(PPCContext& __restrict ctx, uint8_t* base);  // InitViews: batch a primitive's occlusion query, returns it

namespace bots::hybrid {
namespace {

// The one HybridState, published for the renderer plugin before main (hybrid_state.h).
HybridState g_state;
const bool g_state_published = [] {
  char value[32];
  std::snprintf(value, sizeof(value), "%llx", static_cast<unsigned long long>(uintptr_t(&g_state)));
#ifdef _WIN32
  SetEnvironmentVariableA(kHybridStateEnv, value);
#else
  setenv(kHybridStateEnv, value, 1);
#endif
  return true;
}();

constexpr uint32_t kDeviceGlobal = 0x838191B0;  // the XDK D3D device pointer UE3's RHI loads

uint8_t* Raw(uint8_t* base, uint32_t address) {
  return base + (uint64_t(address) + (address >= 0xE0000000u ? 0x1000u : 0u));
}
uint32_t U32(uint8_t* base, uint32_t address) {
  uint32_t v;
  std::memcpy(&v, Raw(base, address), 4);
  return __builtin_bswap32(v);
}
float F32(uint8_t* base, uint32_t address) {
  const uint32_t v = U32(base, address);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void Store(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(Raw(base, address), &value, 4);
}
bool Readable(uint32_t a) { return a >= 0x40000000u && a < 0xFFFF0000u && !(a & 3); }

// Retail AddStaticMesh (82c6d220) returns the DPG policy's ELightInteractionType. That is
// after the guest has picked its receivers and excluded materials it can't light in this pass.
constexpr uint32_t kUncachedLight = 4;
constexpr uint32_t kMeshMinDistSq = 0xd0, kMeshPrimitive = 0xd8;  // read together in InitViews
constexpr uint32_t kPrimitiveScene = 0x04;
constexpr uint32_t kPrimitiveMeshes = 0x14;  // FPrimitiveSceneInfo::StaticMeshes, TIndirectArray
constexpr uint32_t kInteractionLight = 0x0c, kInteractionPrimitive = 0x10;
constexpr uint32_t kLightGuid = 0x14, kLightEnvironment = 0x118;

struct UnmaskedMeshLight {
  uint32_t scene, light;
  HybridUnmaskedLight receiver;
};

// Registration and removal both run on UE3's render thread, before or between scene commands.
std::unordered_map<uint32_t, std::vector<UnmaskedMeshLight>> g_unmasked_meshes;
std::unordered_map<uint32_t, UnmaskedMeshLight> g_unmasked_dynamic;
uint32_t g_unmasked_scene = 0;
bool g_unmasked_dirty = false;

void RememberUnmaskedLight(uint8_t* base, uint32_t scene, uint32_t mesh, uint32_t light) {
  if (U32(base, light + kLightEnvironment) || F32(base, mesh + kMeshMinDistSq) != 0.0f) return;
  const uint32_t primitive = U32(base, mesh + kMeshPrimitive);
  if (!Readable(primitive)) return;
  const uint32_t meshes = U32(base, primitive + kPrimitiveMeshes);
  const uint32_t count = U32(base, primitive + kPrimitiveMeshes + 4);
  // LOD0 starts at distance zero. The primitive's own array also excludes decal draw meshes.
  if (!Readable(meshes)) return;
  bool belongs = false;
  for (uint32_t i = 0; i < count; ++i) {
    if (U32(base, meshes + 4 * i) == mesh) {
      belongs = true;
      break;
    }
  }
  if (!belongs) return;
  auto& links = g_unmasked_meshes[mesh];
  if (std::any_of(links.begin(), links.end(), [light](const auto& link) { return link.light == light; })) return;
  UnmaskedMeshLight& link = links.emplace_back();
  link.scene = scene;
  link.light = light;
  link.receiver.receiver = primitive;
  for (uint32_t i = 0; i < 4; ++i) link.receiver.guid[i] = U32(base, light + kLightGuid + 4 * i);
  g_unmasked_dirty = true;
}

void ForgetLightInteraction(uint8_t* base, uint32_t interaction) {
  const uint32_t light = U32(base, interaction + kInteractionLight);
  const uint32_t primitive = U32(base, interaction + kInteractionPrimitive);
  const uint32_t meshes = U32(base, primitive + kPrimitiveMeshes);
  const uint32_t count = U32(base, primitive + kPrimitiveMeshes + 4);
  if (!Readable(meshes)) return;
  for (uint32_t i = 0; i < count; ++i) {
    const auto it = g_unmasked_meshes.find(U32(base, meshes + 4 * i));
    if (it == g_unmasked_meshes.end()) continue;
    g_unmasked_dirty |= std::erase_if(it->second, [light](const auto& link) { return link.light == light; }) != 0;
    if (it->second.empty()) g_unmasked_meshes.erase(it);
  }
}

void PublishUnmaskedLights(uint8_t* base, uint32_t renderer) {
  if (g_state.fill.load(std::memory_order_relaxed) != 4) return;
  const uint32_t scene = U32(base, renderer);  // FSceneRenderer::Scene
  if (!g_unmasked_dirty && scene == g_unmasked_scene) return;
  g_unmasked_scene = scene;
  g_unmasked_dirty = false;
  std::vector<HybridUnmaskedLight> receivers;
  for (const auto& [mesh, links] : g_unmasked_meshes) {
    for (const auto& link : links) {
      if (link.scene == scene) receivers.push_back(link.receiver);
    }
  }
  for (const auto& [interaction, link] : g_unmasked_dynamic) {
    if (link.scene == scene) receivers.push_back(link.receiver);
  }
  // A component may register several sections with the same light.
  std::sort(receivers.begin(), receivers.end(), [](const auto& a, const auto& b) {
    return a.receiver == b.receiver ? a.guid < b.guid : a.receiver < b.receiver;
  });
  receivers.erase(std::unique(receivers.begin(), receivers.end()), receivers.end());
  std::lock_guard lock(g_state.scene_mutex);
  if (g_state.unmasked_lights != receivers) {
    g_state.unmasked_lights.swap(receivers);
    ++g_state.unmasked_light_revision;
  }
}

int EnvInt(const char* name, int fallback) {
  const char* v = std::getenv(name);
  return v && *v ? std::atoi(v) : fallback;
}

double ThreadCpuMs() {
#ifdef _WIN32
  FILETIME c, e, k, u;
  GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
  auto t = [](const FILETIME& f) { return double((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e4; };
  return t(k) + t(u);
#else
  timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return double(ts.tv_sec) * 1e3 + double(ts.tv_nsec) / 1e6;
#endif
}

std::atomic<int> g_suppress{0};  // 0 render, 1 skip Render(), 2 skip it but keep its visibility pass
int g_suppress_mode = 1;         // what A/B toggles to
std::atomic<bool> g_dump_view{false}, g_log_camera{false};
// B-323: per published camera (seq % 64), whether that frame is a stylized counter-kill's, which the game draws itself
// (scene_feed.cpp, StylizedKill). Written on the game thread with the camera, read by Render on the render thread.
std::array<std::atomic<uint8_t>, 64> g_port_scene{};
int g_camera_every = 0;
int g_ab_seconds = 0;

// FSceneView (this build), from a dump of a live view (BOTS_HYBRID_CAMERA, "hybrid dumpview") cross-checked against
// UE3's field order: +0x00 Family, +0x04 State, +0x24 X, +0x28 Y, +0x2C SizeX, +0x30 SizeY (floats),
// +0x34..+0x40 RenderTargetX/Y/SizeX/SizeY (ints), then FMatrix ViewMatrix +0x50, ProjectionMatrix +0x90,
// ViewProjectionMatrix +0x110, InvProjectionMatrix +0x150, InvViewProjectionMatrix +0x190, FVector4 ViewOrigin +0x1D0.
// B-240: between the projection and the view-projection, FLinearColor BackgroundColor +0xD0, OverlayColor +0xE0 and
// ColorScale +0xF0 (dumps at 83650's fade-in: OverlayColor (0, 0, 0, 0.6558), ColorScale (1, 1, 1, 1), and the port's
// composite multiplier c5.rgb = 0.3442 = 1 - 0.6558; after the fade, OverlayColor.a = 0).
constexpr uint32_t kFamilyTime = 0x1C, kFamilyDeltaTime = 0x20, kFamilyRealTime = 0x24;
constexpr uint32_t kOverlayColor = 0xE0, kColorScale = 0xF0;
constexpr uint32_t kViewRect = 0x24, kViewMatrix = 0x50, kProjMatrix = 0x90, kViewProjMatrix = 0x110,
                   kInvViewProjMatrix = 0x190, kViewOrigin = 0x1D0;

void ReadMatrix(uint8_t* base, uint32_t at, float* m) {
  for (int i = 0; i < 16; ++i) m[i] = F32(base, at + 4 * i);
}

// A UE3 perspective projection (row vectors, z' = w): rejects a view whose layout isn't the one above.
bool LooksLikeProjection(const float* m) {
  return m[0] > 0.1f && m[0] < 20 && m[5] > 0.1f && m[5] < 40 && std::fabs(m[11] - 1) < 1e-4f &&
         std::fabs(m[15]) < 1e-4f && std::fabs(m[1]) < 1e-4f && std::fabs(m[4]) < 1e-4f;
}

void DumpView(uint8_t* base, uint32_t family, uint32_t view) {
  REXLOG_INFO("hybrid: view family {:08X}:", family);
  for (uint32_t o = 0; o < 0x60; o += 16)
    REXLOG_INFO("hybrid:   fam +{:03X}: {:08X} {:08X} {:08X} {:08X}", o, U32(base, family + o),
                U32(base, family + o + 4), U32(base, family + o + 8), U32(base, family + o + 12));
  REXLOG_INFO("hybrid: view {:08X}:", view);
  for (uint32_t o = 0; o < 0x400; o += 16)
    REXLOG_INFO("hybrid:   view +{:03X}: {:08X} {:08X} {:08X} {:08X} | {:.5g} {:.5g} {:.5g} {:.5g}", o,
                U32(base, view + o), U32(base, view + o + 4), U32(base, view + o + 8), U32(base, view + o + 12),
                F32(base, view + o), F32(base, view + o + 4), F32(base, view + o + 8), F32(base, view + o + 12));
}

void Mul(const float* a, const float* b, float* out) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      float s = 0;
      for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c];
      out[r * 4 + c] = s;
    }
}

bool Invert(const float* m, float* out) {
  double inv[16], a[16];
  for (int i = 0; i < 16; ++i) a[i] = m[i];
  inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
           a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
  inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
           a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
  inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
           a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
  inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
            a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
  inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
           a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
  inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
           a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
  inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
           a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
  inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
            a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
  inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
           a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
  inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
           a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
  inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
            a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
  inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
            a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
  inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
           a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
  inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
           a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
  inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
            a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
  inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
            a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
  const double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
  if (std::fabs(det) < 1e-30) return false;
  for (int i = 0; i < 16; ++i) out[i] = float(inv[i] / det);
  return true;
}

// The camera of a view, from its matrices (so it is exactly what the scene renderer would have used).
bool ReadCamera(uint8_t* base, uint32_t family, uint32_t view, HybridCamera& cam) {
  ReadMatrix(base, view + kViewMatrix, cam.view);
  ReadMatrix(base, view + kProjMatrix, cam.proj);
  if (!LooksLikeProjection(cam.proj)) return false;
  // The game's own products, so the host renderer uses exactly the scene renderer's matrices.
  ReadMatrix(base, view + kViewProjMatrix, cam.view_proj);
  ReadMatrix(base, view + kInvViewProjMatrix, cam.inv_view_proj);
  for (int i = 0; i < 4; ++i) cam.rect[i] = F32(base, view + kViewRect + 4 * i);
  {  // B-240: the screen fade; anything out of range reads as no fade
    auto unit = [](float x, float d) { return std::isfinite(x) && x >= 0 && x <= 16 ? x : d; };
    const float a = std::clamp(unit(F32(base, view + kOverlayColor + 12), 0), 0.0f, 1.0f);
    cam.fade_amount = a;
    for (int i = 0; i < 3; ++i) {
      cam.fade_scale[i] = unit(F32(base, view + kColorScale + 4 * i), 1) * (1 - a);
      cam.fade_overlay[i] = unit(F32(base, view + kOverlayColor + 4 * i), 0) * a;
    }
  }
  {  // B-446: the game's Brightness option is UE3's UClient::DisplayGamma (GEngine->Client, +0x2D4 and +0x44)
    const uint32_t engine = U32(base, 0x8380D380);
    const uint32_t client = Readable(engine) ? U32(base, engine + 0x2D4) : 0;
    if (Readable(client)) cam.display_gamma = F32(base, client + 0x44);
  }
  static bool checked = false;  // once: our product and inverse agree with the stored ones
  if (!checked) {
    checked = true;
    float vp[16], inv[16];
    Mul(cam.view, cam.proj, vp);
    Invert(vp, inv);
    double dvp = 0, dinv = 0;
    for (int i = 0; i < 16; ++i) {
      dvp = std::max(dvp, double(std::fabs(vp[i] - cam.view_proj[i]) / (1 + std::fabs(cam.view_proj[i]))));
      dinv = std::max(dinv, double(std::fabs(inv[i] - cam.inv_view_proj[i]) / (1 + std::fabs(cam.inv_view_proj[i]))));
    }
    REXLOG_INFO("hybrid: FSceneView check: view*proj vs stored ViewProjection rel. err {:.2g}, inverse {:.2g}; "
                "ViewOrigin ({:.1f}, {:.1f}, {:.1f})", dvp, dinv, F32(base, view + kViewOrigin),
                F32(base, view + kViewOrigin + 4), F32(base, view + kViewOrigin + 8));
  }
  // View = Translation(-L) * R: row 3 = -L * R, so L = -row3 * R^T (R orthonormal).
  const float* v = cam.view;
  for (int i = 0; i < 3; ++i) cam.location[i] = -(v[12] * v[i * 4] + v[13] * v[i * 4 + 1] + v[14] * v[i * 4 + 2]);
  // R = InverseRotation(Rotation) * axis swap: its columns 0, 1, 2 are the camera's right, up and forward (world).
  const double fx = v[2], fy = v[6], fz = v[10], rz = v[8], uz = v[9];
  constexpr double k = 32768.0 / 3.14159265358979323846;
  const double pitch = std::atan2(fz, std::hypot(fx, fy)), yaw = std::atan2(fy, fx), roll = std::atan2(-rz, uz);
  cam.rotation[0] = int32_t(std::lround(pitch * k)) & 0xFFFF;
  cam.rotation[1] = int32_t(std::lround(yaw * k)) & 0xFFFF;
  cam.rotation[2] = int32_t(std::lround(roll * k)) & 0xFFFF;
  cam.fov = float(2 * std::atan(1.0 / cam.proj[0]) * 180 / 3.14159265358979323846);
  return true;
}

std::string CameraJson(const HybridCamera& c) {
  std::string s = "{\"seq\":" + std::to_string(c.seq);
  auto arr = [&](const char* name, const float* f, int n) {
    s += ",\"";
    s += name;
    s += "\":[";
    char b[32];
    for (int i = 0; i < n; ++i) std::snprintf(b, sizeof(b), "%s%.7g", i ? "," : "", f[i]), s += b;
    s += ']';
  };
  arr("view", c.view, 16);
  arr("proj", c.proj, 16);
  char b[96];
  std::snprintf(b, sizeof(b), ",\"fov\":%.5g", c.fov);
  s += b;
  arr("location", c.location, 3);
  std::snprintf(b, sizeof(b), ",\"rotation\":[%d,%d,%d]", c.rotation[0], c.rotation[1], c.rotation[2]);
  s += b;
  arr("rect", c.rect, 4);
  std::snprintf(b, sizeof(b), ",\"time\":%.4f", c.time);
  s += b;
  return s + "}";
}

// Render-command order is game-thread order: the render thread pops the camera the game thread pushed for the same
// view family.
std::mutex g_fifo_mutex;
std::deque<uint32_t> g_fifo;  // seqs of view families with a scene, not yet rendered
thread_local uint32_t t_render_seq = 0;
thread_local bool t_suppressed_visibility = false;  // answer GetQueryResult at once (mode 2 and just after)
std::atomic<uint64_t> g_queries_answered{0};
// B-308: InitViews allocates a primitive's occlusion query and Render issues it later. In a suppressed frame (mode 2)
// Render is skipped, so those queries are never issued and nothing will ever complete them. The suppressed frames' own
// reads are answered at once, but a primitive's history entry (and the query in it) outlives that: the next time the
// primitive is tested can be minutes later, in a real frame, and then GetQueryResult(bWait = 1) waits forever. The set
// holds the queries allocated in suppressed frames; a read of one of them is answered "visible" at once.
// BOTS_QUERY_UNISSUED=0 turns this off (the bounded wait below still catches such a query, after its timeout).
thread_local bool t_render_skipped = false;  // inside InitViews of a suppressed frame
std::mutex g_unissued_mutex;
std::unordered_set<uint32_t> g_unissued;
std::atomic<uint64_t> g_unissued_answered{0};

// B-210 diagnostics (BOTS_HYBRID_TRACE=<n>): log the next n view families and scene renders (what each did).
int TraceBudget() {
  static std::atomic<int> left{[] { const char* v = std::getenv("BOTS_HYBRID_TRACE"); return v ? std::atoi(v) : 0; }()};
  return left.load(std::memory_order_relaxed) > 0 ? left.fetch_sub(1, std::memory_order_relaxed) : 0;
}

struct Stats {
  uint64_t families = 0, scene_families = 0, renders = 0, suppressed = 0, markers = 0, by_site[4] = {};
  uint64_t port_kill = 0;             // B-323: stylized counter-kill frames the game drew itself
  double render_ms = 0;               // inside FSceneRenderer::Render (wall)
  double visibility_ms = 0;           // suppress 2: InitViews + LastRenderTime pass (wall)
  double rt_cpu_ms = 0, gt_cpu_ms = 0;  // thread CPU between consecutive frames on the render / game thread
  uint64_t rt_frames = 0, gt_frames = 0;
};
std::mutex g_stats_mutex;
Stats g_stats;
double g_rt_last = -1, g_gt_last = -1;
std::chrono::steady_clock::time_point g_report{}, g_ab_next{};

void Report(std::chrono::steady_clock::time_point now) {
  std::lock_guard lock(g_stats_mutex);
  if (g_report == std::chrono::steady_clock::time_point{}) g_report = now;
  const double secs = std::chrono::duration<double>(now - g_report).count();
  if (secs < 10) return;
  const Stats& s = g_stats;
  const HybridState& st = g_state;
  REXLOG_INFO(
      "hybrid: {:.1f} s, suppress {}, fill {}: {:.1f} fps (view families), render thread CPU {:.2f} ms/frame, "
      "FSceneRenderer::Render {:.2f} ms/frame ({} run, {} skipped, visibility {:.2f} ms/frame, {} queries answered), game thread CPU {:.2f} ms/frame; sites "
      "{}/{}/{}/{}, markers {} written {} seen {} filled, {} counter-kill frames by the game",
      secs, g_suppress.load(), st.fill.load(), double(s.families) / secs,
      s.rt_frames ? s.rt_cpu_ms / double(s.rt_frames) : 0.0, s.renders ? s.render_ms / double(s.renders) : 0.0,
      s.renders, s.suppressed, s.suppressed ? s.visibility_ms / double(s.suppressed) : 0.0,
      g_queries_answered.exchange(0), s.gt_frames ? s.gt_cpu_ms / double(s.gt_frames) : 0.0, s.by_site[0], s.by_site[1],
      s.by_site[2], s.by_site[3], s.markers, st.markers_seen.load(), st.fills_drawn.load(), s.port_kill);
  g_stats = {};
  g_report = now;
}

// A type-0 register write of `value` to the marker register, appended to the D3D device's ring (as the runtime's own
// inline packet writers do: +0x30 is the last written dword, +0x38 the limit; sub_8231FA50 makes room).
void EmitMarker(PPCContext& ctx, uint8_t* base, uint32_t value) {
  const uint32_t dev = U32(base, kDeviceGlobal);
  if (!Readable(dev)) return;
  uint32_t ring = U32(base, dev + 0x30);
  if (ring > U32(base, dev + 0x38)) {
    PPCContext saved = ctx;
    ctx.r3.u64 = dev;
    sub_8231FA50(ctx, base);
    ring = ctx.r3.u32;
    ctx = saved;
  }
  Store(base, ring + 4, kHybridMarkerRegister);  // type 0, one register
  Store(base, ring + 8, value);
  Store(base, dev + 0x30, ring + 8);
}

}  // namespace

bool Command(const std::string& cmd) {
  auto arg = [&](const char* prefix) -> int {
    return std::atoi(cmd.c_str() + std::strlen(prefix));
  };
  if (cmd.rfind("hybrid suppress ", 0) == 0) {
    g_suppress = arg("hybrid suppress ");
  } else if (cmd.rfind("hybrid fill ", 0) == 0) {
    g_state.fill = uint32_t(arg("hybrid fill "));
  } else if (cmd == "hybrid camera") {
    g_log_camera = true;
  } else if (cmd == "hybrid dumpview") {
    g_dump_view = true;
  } else if (cmd.rfind("hybrid dualshot", 0) == 0) {
    // The tag names the files; keep it to [A-Za-z0-9_-].
    std::string tag = cmd.size() > 16 ? cmd.substr(16) : "shot";
    for (char& c : tag)
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
    std::snprintf(g_state.dual_tag, sizeof(g_state.dual_tag), "%s", tag.c_str());
    g_state.dual_shots.fetch_add(1, std::memory_order_release);
  } else if (cmd.rfind("hybrid n1variant", 0) == 0) {
    // B-236 debug A/B: "hybrid n1variant <k>" hands every particle emitter variant bits k (N1Emitter::pad1, n1ffi
    // particles.rs): 8 puts back n1's old (mirrored) sprite roll sense; 0 is the default.
    const unsigned k = unsigned(std::strtoul(cmd.c_str() + 16, nullptr, 10));
    g_state.n1_variant.store(k, std::memory_order_release);
    REXLOG_INFO("hybrid: n1 variant {}", k);
    return true;
  } else if (cmd.rfind("hybrid n1debug", 0) == 0) {
    // B-230 debug A/B: "hybrid n1debug <bits>" passes n1 its debug switches (n1_set_debug_bits, next frame on, no new
    // feed needed): 1 draws level dynamic lights in the plain LightColor / 255 * Brightness colour instead of UE3's
    // sRGB-decoded one; 0 is the default.
    const unsigned k = unsigned(std::strtoul(cmd.c_str() + 14, nullptr, 10));
    g_state.n1_debug_bits.store(k, std::memory_order_release);
    REXLOG_INFO("hybrid: n1 debug bits {}", k);
    return true;
  } else if (cmd.rfind("hybrid maxdraw", 0) == 0) {
    // B-242 A/B: "hybrid maxdraw <0|1>" turns n1's MaxDrawCount cap off or on (HybridState::max_draw).
    const unsigned k = unsigned(std::strtoul(cmd.c_str() + 14, nullptr, 10));
    g_state.max_draw.store(k ? 1 : 0, std::memory_order_release);
    REXLOG_INFO("hybrid: n1 max draw count {}", k ? "on" : "off");
    return true;
  } else if (cmd.rfind("hybrid quad", 0) == 0) {
    // B-229: "hybrid quad <word> <n> [<max distance>] [emitter] [v<k>]" or "hybrid quad off" (HybridState::quad_*).
    // B-236: "emitter" gives n1 every particle of each picked particle's emitter, as the port's kept draw has them;
    // "v<k>" asks n1 to draw those sprites with orientation variant k (N1Emitter::pad1, n1ffi particles.rs).
    char word[64] = {};
    unsigned n = 0;
    int used = 0;
    const int got = std::sscanf(cmd.c_str() + 11, " %63s %u%n", word, &n, &used);
    float dist = 0;
    bool whole = false;
    unsigned variant = 0;
    if (got >= 2) {
      std::istringstream rest(cmd.substr(11 + size_t(used)));
      for (std::string tok; rest >> tok;) {
        if (tok == "emitter") whole = true;
        else if (tok.size() > 1 && tok[0] == 'v') variant = unsigned(std::strtoul(tok.c_str() + 1, nullptr, 10));
        else dist = std::strtof(tok.c_str(), nullptr);
      }
    }
    std::lock_guard lock(g_state.quad_mutex);
    if (got >= 2 && n > 0 && std::strcmp(word, "off") != 0) {
      g_state.quad_word = word, g_state.quad_n = n, g_state.quad_max_dist = dist;
      g_state.quad_emitter = whole, g_state.quad_variant = variant;
      g_state.quad_on.store(1, std::memory_order_release);
    } else {
      g_state.quad_word.clear(), g_state.quad_n = 0, g_state.quad_keep.clear();
      g_state.quad_on.store(0, std::memory_order_release);
    }
    REXLOG_INFO("hybrid: quad filter {} {} (max distance {}{}, variant {})",
                g_state.quad_on.load() ? g_state.quad_word : "off", g_state.quad_n, g_state.quad_max_dist,
                g_state.quad_emitter ? ", whole emitters" : "", g_state.quad_variant);
    return true;
  } else {
    return false;
  }
  REXLOG_INFO("hybrid: {} -> suppress {}, fill {}", cmd, g_suppress.load(), g_state.fill.load());
  return true;
}

}  // namespace bots::hybrid

using namespace bots::hybrid;
using bots::HybridCamera;
using bots::HybridState;

// The environment-driven mode (suppress, fill, dual) is read once. B-221: InstallOpenHooks reads it at start-up too, so
// the renderer knows fill 4 from its first frame and can start n1 during the intro movies, not at the first scene.
namespace bots::hybrid {
void InitFromEnv() {
  static const bool init = [] {
    // The new renderer's defaults (renderer_choice.h): the game's 3D scene suppressed (mode 2 keeps its visibility
    // pass) and drawn by n1 (fill 4). The environment overrides both.
    const bool n1 = bots::UseN1();
    g_suppress = EnvInt("BOTS_HYBRID_SUPPRESS", n1 ? 2 : 0);
    if (g_suppress) g_suppress_mode = g_suppress;
    if (const int m = EnvInt("BOTS_HYBRID_AB_MODE", 0)) g_suppress_mode = m;
    g_state.fill = uint32_t(bots::HybridFill());
    g_state.split_forced = bots::SplitForcesPre1Now() ? 1 : 0;
    g_camera_every = EnvInt("BOTS_HYBRID_CAMERA", 0);
    g_ab_seconds = EnvInt("BOTS_HYBRID_AB", 0);
    if (EnvInt("BOTS_HYBRID_DUAL", 0)) {
      // Both renderers in one frame: the game's own scene stays, so nothing is suppressed or toggled.
      g_state.dual = 1;
      g_state.fill = 4;
      g_suppress = 0;
      g_ab_seconds = 0;
    }
    REXLOG_INFO("hybrid: BeginRenderingViewFamily hooked: suppress {}, fill {}, camera log every {} frames, A/B {} s",
                g_suppress.load(), g_state.fill.load(), g_camera_every, g_ab_seconds);
    return true;
  }();
  (void)init;
}
}  // namespace bots::hybrid

// BeginRenderingViewFamily(FCanvas* r3, FSceneViewFamily* r4), game thread.
namespace bots::hybrid {
void InstallOpenHooks();  // B-199, end of file
}
extern "C" void sub_82BB3230(PPCContext& __restrict ctx, uint8_t* base) {
  bots::hybrid::InstallOpenHooks();
  bots::hybrid::InitFromEnv();
  const auto now = std::chrono::steady_clock::now();
  if (g_ab_seconds > 0) {
    if (g_ab_next == std::chrono::steady_clock::time_point{}) g_ab_next = now + std::chrono::seconds(g_ab_seconds);
    if (now >= g_ab_next) {
      g_ab_next = now + std::chrono::seconds(g_ab_seconds);
      g_suppress = g_suppress.load() ? 0 : g_suppress_mode;
      REXLOG_INFO("hybrid: A/B -> suppress {}", g_suppress.load());
      std::lock_guard lock(g_stats_mutex);
      g_stats = {};  // each report covers one setting
      g_report = now;
    }
  }
  Report(now);

  const uint32_t family = ctx.r4.u32;
  const uint32_t views = U32(base, family), count = U32(base, family + 4), scene = U32(base, family + 0x10);
  const uint32_t site = ctx.lr == 0x825D51F8 ? 0 : ctx.lr == 0x825D5990 ? 1 : ctx.lr == 0x825D5D30 ? 2 : 3;
  {
    std::lock_guard lock(g_stats_mutex);
    ++g_stats.families, ++g_stats.by_site[site];
    if (scene) ++g_stats.scene_families;
    const double cpu = ThreadCpuMs();
    if (g_gt_last >= 0) g_stats.gt_cpu_ms += cpu - g_gt_last, ++g_stats.gt_frames;
    g_gt_last = cpu;
  }
  static uint32_t logged_sites = 0;
  if (!(logged_sites & (1u << site))) {
    logged_sites |= 1u << site;
    REXLOG_INFO("hybrid: view family from site {} (lr {:08X}): {} views, scene {:08X}, show flags {:08X}{:08X}", site,
                uint32_t(ctx.lr), count, scene, U32(base, family + 0x14), U32(base, family + 0x18));
  }
  if (TraceBudget() > 0)
    REXLOG_INFO("hybrid trace: family site {} views {} scene {:08X} published {}", site, count, scene,
                g_state.published.load(std::memory_order_relaxed));
  if (bots::N1ViewLogOn() && (!scene || !count) && bots::N1ViewLogGate(0x2000 + site, (scene ? 1 : 0) + count * 2))
    REXLOG_INFO("viewlog: family site {} has no scene or views (scene {:08X}, views {})", site, scene, count);
  if (count && Readable(views)) {
    const uint32_t view = U32(base, views);
    if (Readable(view)) {
      static bool dumped = false;
      if (!dumped && scene) dumped = true, DumpView(base, family, view);
      if (g_dump_view.exchange(false)) DumpView(base, family, view);
      if (scene) {
        const uint32_t seq = g_state.published.load(std::memory_order_relaxed) + 1;
        HybridCamera& cam = g_state.cameras[seq % HybridState::kCameras];
        if (ReadCamera(base, family, view, cam)) {
          cam.seq = seq;
          cam.time = F32(base, family + kFamilyTime);
          cam.real_time = F32(base, family + kFamilyRealTime);
          cam.view_state = U32(base, view + 4);
          cam.scene = scene;
          if (g_state.fill.load(std::memory_order_relaxed) == 4) {
            bots::scenefeed::UpdateGodRays(base, cam, F32(base, family + kFamilyDeltaTime));
            bots::scenefeed::ReadMotionBlur(base, cam);
          } else {
            cam.god_exposure = 0;
          }
          // Split-screen: one family, one FSceneView per local player. The first is `cam`; give the others their own
          // camera so the renderer can draw each into its half (before this, only the first view was ever drawn and the
          // second half stayed empty once n1 took over from the game's own renderer). BOTS_N1_VIEWS=0: first view only.
          cam.views = 1;
          static const bool all_views = EnvInt("BOTS_N1_VIEWS", 1) != 0;
          if (all_views && g_state.fill.load(std::memory_order_relaxed) == 4)
            for (uint32_t i = 1; i < count && i <= uint32_t(HybridState::kExtraViews); ++i) {
              const uint32_t v = U32(base, views + 4 * i);
              HybridCamera& extra = g_state.cameras_extra[seq % HybridState::kCameras][i - 1];
              if (!Readable(v) || !ReadCamera(base, family, v, extra)) break;
              extra.seq = seq;
              extra.time = cam.time;
              extra.real_time = cam.real_time;
              extra.view_state = U32(base, v + 4);
              extra.scene = scene;
              extra.motion_blur = cam.motion_blur;
              extra.motion_stretch = cam.motion_stretch;
              extra.god_exposure = 0;  // the god-ray state follows player 1's effect only
              extra.views = 1;
              cam.views = i + 1;
            }
          g_state.published.store(seq, std::memory_order_release);
          if (bots::N1ViewLogOn()) {  // BOTS_N1_VIEWLOG: one line per view family (a second in the same frame shows as a second rect)
            const uint64_t rect_key = (uint64_t(uint32_t(cam.rect[0])) << 48) ^ (uint64_t(uint32_t(cam.rect[1])) << 32) ^
                                      (uint64_t(uint32_t(cam.rect[2])) << 16) ^ uint64_t(uint32_t(cam.rect[3]));
            if (bots::N1ViewLogGate(0x1000 ^ rect_key, count * 31 + site))
            {
              std::string rects;  // every view of the family (the camera published above is the first one's)
              for (uint32_t i = 0; i < count && i < 4; ++i) {
                const uint32_t v = U32(base, views + 4 * i);
                if (!Readable(v)) continue;
                rects += fmt::format(" [{:.0f},{:.0f} {:.0f}x{:.0f} at {:.0f},{:.0f},{:.0f}]", F32(base, v + kViewRect),
                                     F32(base, v + kViewRect + 4), F32(base, v + kViewRect + 8), F32(base, v + kViewRect + 12),
                                     F32(base, v + kViewOrigin), F32(base, v + kViewOrigin + 4), F32(base, v + kViewOrigin + 8));
              }
              REXLOG_INFO("viewlog: family seq {} site {} views {} rect {:.0f},{:.0f} {:.0f}x{:.0f} loc ({:.0f}, {:.0f}, {:.0f}) time {:.2f} views:{}",
                          seq, site, count, cam.rect[0], cam.rect[1], cam.rect[2], cam.rect[3], cam.location[0],
                          cam.location[1], cam.location[2], cam.time, rects);
            }
          }
          if (g_log_camera.exchange(false) || (g_camera_every > 0 && seq % uint32_t(g_camera_every) == 0))
            REXLOG_INFO("hybrid: camera {}", CameraJson(cam));
          {
            std::lock_guard lock(g_fifo_mutex);
            g_fifo.push_back(seq);
            if (g_fifo.size() > 16) g_fifo.pop_front();
          }
          // The frame's scene, published before the render command that draws it exists: the render thread can no
          // longer reach this camera's marker first and draw the previous frame's scene (doubling, stutter).
          // B-345: the kill state first, so the feed's culling of a native kill frame uses this frame's.
          if (g_state.fill.load(std::memory_order_relaxed) == 4) {
            bots::scenefeed::UpdateStylizedKill(base);
            g_port_scene[seq % g_port_scene.size()].store(bots::scenefeed::StylizedKillToGame(), std::memory_order_release);
          }
          if (bots::scenefeed::LiveAtDraw()) bots::scenefeed::Live(base);
        }
      }
    }
  }
  __imp__sub_82BB3230(ctx, base);
}

// RenderViewFamily_RenderThread(FSceneRenderer* r3), render thread (or the game thread without one).
extern "C" void sub_82BB3128(PPCContext& __restrict ctx, uint8_t* base) {
  {
    std::lock_guard lock(g_fifo_mutex);
    t_render_seq = g_fifo.empty() ? 0 : g_fifo.front();
    if (!g_fifo.empty()) g_fifo.pop_front();
  }
  {
    std::lock_guard lock(g_stats_mutex);
    const double cpu = ThreadCpuMs();
    if (g_rt_last >= 0) g_stats.rt_cpu_ms += cpu - g_rt_last, ++g_stats.rt_frames;
    g_rt_last = cpu;
  }
  __imp__sub_82BB3128(ctx, base);
}

// B-308: UE3's GetQueryResult(q, out, bWait = 1) is `do r = GetData(q, out, 4, 1); while (r == S_FALSE || r < 0)`, with no
// timeout. A query nothing will complete (never issued to the GPU stream, or ended but never resolved) freezes the render
// thread there, and with it the load that waits for it (seen twice in ~60 level loads on a Deck, with the host idle).
// Run the same loop here, and after BOTS_QUERY_WAIT_MS (default 3000; 0 = the game's unbounded loop) answer "visible",
// as the suppressed path does. Once a query has timed out, the next ones get 20 ms for two seconds, so a frame of stale
// queries costs milliseconds, not seconds. Nothing is logged unless a query times out.
extern "C" void sub_8232BF00(PPCContext& __restrict ctx, uint8_t* base);  // D3D query GetData(q, out, size, flush)

namespace {
int64_t QueryWaitMs() {
  static const int64_t ms = EnvInt("BOTS_QUERY_WAIT_MS", 3000);
  return ms;
}

void LogStuckQuery(uint8_t* base, uint32_t query, uint32_t result, int64_t waited_ms) {
  static std::atomic<int> lines{0};
  if (lines.fetch_add(1, std::memory_order_relaxed) >= 8) return;
  std::string q;
  if (Readable(query)) {
    char t[32];
    for (uint32_t o : {0x04u, 0x14u, 0x18u, 0x1Cu, 0x94u}) {
      std::snprintf(t, sizeof(t), " +%02X=%08X", o, U32(base, query + o));
      q += t;
    }
    // The first tile's sample-count block, found the way GetData finds it.
    const uint32_t w = U32(base, query + 0x1C);
    const uint32_t block = (((w >> 20) + 0x200) & 0x1000) + (w & 0x1FFFFFFF) + 0xC0000000u;
    if (Readable(block) && Readable(block + 0x3C)) {
      q += " block";
      for (uint32_t o = 0; o < 0x40; o += 4) {
        std::snprintf(t, sizeof(t), " %08X", U32(base, block + o));
        q += t;
      }
    }
  }
  REXLOG_WARN("hybrid: a query result never arrived (B-308): query {:08X} GetData {:08X} after {} ms; answering visible; "
              "suppress {} capture_frames {} n1_ready {};{}",
              query, result, waited_ms, g_suppress.load(), g_state.capture_frames.load(), g_state.n1_ready.load(), q);
}

void BoundedQueryWait(PPCContext& ctx, uint8_t* base, int64_t limit_ms) {
  using Clock = std::chrono::steady_clock;
  static std::atomic<int64_t> short_until_ms{0};  // steady-clock ms until which the limit is 20 ms
  auto now_ms = [] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
  };
  const PPCContext saved = ctx;
  const uint32_t query = saved.r3.u32, out = saved.r4.u32;
  const auto start = Clock::now();
  if (now_ms() < short_until_ms.load(std::memory_order_relaxed)) limit_ms = std::min<int64_t>(limit_ms, 20);
  for (uint32_t spins = 0;; ++spins) {
    ctx = saved;
    ctx.r3.u64 = query, ctx.r4.u64 = out, ctx.r5.u64 = 4, ctx.r6.u64 = 1;
    sub_8232BF00(ctx, base);
    const uint32_t result = ctx.r3.u32;
    if (result != 1 && int32_t(result) >= 0) {  // S_OK: the result is in *out
      ctx = saved;
      ctx.r3.u64 = 1;
      return;
    }
    const int64_t waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (waited >= limit_ms) {
      LogStuckQuery(base, query, result, waited);
      short_until_ms.store(now_ms() + 2000, std::memory_order_relaxed);
      ctx = saved;
      if (Readable(out)) Store(base, out, 4096);
      ctx.r3.u64 = 1;
      return;
    }
    if (spins < 2000) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
}
}  // namespace

// InitViews gives a primitive an occlusion query here (UE3 issues it later, in Render's BeginOcclusionTests, which a
// suppressed frame skips): note the queries a suppressed frame allocated, see g_unissued.
extern "C" void sub_82C6ADB8(PPCContext& __restrict ctx, uint8_t* base) {
  __imp__sub_82C6ADB8(ctx, base);
  static const bool track = EnvInt("BOTS_QUERY_UNISSUED", 1) != 0;
  if (track && Readable(ctx.r3.u32)) {
    std::lock_guard lock(g_unissued_mutex);
    if (t_render_skipped) g_unissued.insert(ctx.r3.u32);
    else g_unissued.erase(ctx.r3.u32);  // a pooled query, issued by this frame's drawing
  }
}

// UE3 GetQueryResult(q, out, bWait): InitViews reads the occlusion queries the previous frame's drawing issued. With the
// drawing suppressed nothing issues them, so bWait = 1 waits forever (mode 2 hung on the first level load). Inside a
// suppressed InitViews, answer "visible" at once; the host renderer will own occlusion.
extern "C" void sub_82D3E358(PPCContext& __restrict ctx, uint8_t* base) {
  if (t_suppressed_visibility) {
    if (Readable(ctx.r4.u32)) Store(base, ctx.r4.u32, 4096);
    g_queries_answered.fetch_add(1, std::memory_order_relaxed);
    ctx.r3.u64 = 1;
    return;
  }
  if (ctx.r5.u32 != 0 && Readable(ctx.r3.u32)) {
    bool unissued = false;
    {
      std::lock_guard lock(g_unissued_mutex);
      unissued = g_unissued.erase(ctx.r3.u32) != 0;
    }
    if (unissued) {
      if (Readable(ctx.r4.u32)) Store(base, ctx.r4.u32, 4096);
      const uint64_t n = g_unissued_answered.fetch_add(1, std::memory_order_relaxed) + 1;
      if ((n & (n - 1)) == 0) {  // 1, 2, 4, 8, ...
        REXLOG_INFO("hybrid: answered a query InitViews allocated in a suppressed frame at once (B-308): {} so far", n);
      }
      ctx.r3.u64 = 1;
      return;
    }
  }
  const int64_t limit_ms = QueryWaitMs();
  if (ctx.r5.u32 == 0 || limit_ms <= 0) {  // a poll, or BOTS_QUERY_WAIT_MS=0: the game's own loop
    __imp__sub_82D3E358(ctx, base);
    return;
  }
  BoundedQueryWait(ctx, base, limit_ms);
}

extern "C" void sub_82C6D220(PPCContext& __restrict ctx, uint8_t* base) {
  const uint32_t scene = ctx.r3.u32, mesh = ctx.r4.u32, light = ctx.r5.u32;
  __imp__sub_82C6D220(ctx, base);
  if (ctx.r3.u32 == kUncachedLight) RememberUnmaskedLight(base, scene, mesh, light);
}

extern "C" void sub_82BCEB18(PPCContext& __restrict ctx, uint8_t* base) {
  g_unmasked_dirty |= g_unmasked_meshes.erase(ctx.r3.u32) != 0;
  __imp__sub_82BCEB18(ctx, base);
}

extern "C" void sub_82BCDEA8(PPCContext& __restrict ctx, uint8_t* base) {
  const uint32_t interaction = ctx.r3.u32, light = ctx.r4.u32, primitive = ctx.r5.u32;
  const bool dynamic = ctx.r6.u32 != 0, lightmapped = ctx.r7.u32 != 0;
  __imp__sub_82BCDEA8(ctx, base);
  // The proxy already accepted this light in Create (82bcf518).
  // Skeletal proxies submit their sections via DrawDynamicElements.
  // They get these links without going through AddStaticMesh at all.
  if (!dynamic || lightmapped || U32(base, primitive + kPrimitiveMeshes + 4) || U32(base, light + kLightEnvironment))
    return;
  auto& link = g_unmasked_dynamic[interaction];
  link.scene = U32(base, primitive + kPrimitiveScene);
  link.light = light;
  link.receiver.receiver = primitive;
  for (uint32_t i = 0; i < 4; ++i) link.receiver.guid[i] = U32(base, light + kLightGuid + 4 * i);
  g_unmasked_dirty = true;
}

extern "C" void sub_82BCE128(PPCContext& __restrict ctx, uint8_t* base) {
  if (!g_unmasked_dynamic.empty()) g_unmasked_dirty |= g_unmasked_dynamic.erase(ctx.r3.u32) != 0;
  if (!g_unmasked_meshes.empty()) ForgetLightInteraction(base, ctx.r3.u32);
  __imp__sub_82BCE128(ctx, base);
}

// FSceneRenderer::Render(), render thread.
extern "C" void sub_82BB1E78(PPCContext& __restrict ctx, uint8_t* base) {
  const uint32_t renderer = ctx.r3.u32;
  // Leaving mode 2: its InitViews calls took queries for primitives that no drawing then issued, so the first real
  // frames' InitViews would wait on them forever too. Answer queries for two real frames, until fresh ones exist.
  static int last_suppress = 0, answer_frames = 0;
  int suppress_now = g_suppress.load(std::memory_order_relaxed);
  // B-187: the SpeedTree capture needs the game's own draws; let some real frames through in mode 2.
  bool capturing = false;
  // B-243: until n1 has built its pipelines (the startup step: minutes on a cold cache, the first run after an update),
  // its frame would miss whatever has no pipeline yet: its clear colour where the level should be. The game draws its
  // own scene meanwhile, then hands over. BOTS_N1_PORT_UNTIL_READY=0: n1 draws from the start, as before.
  static const bool port_until_ready = EnvInt("BOTS_N1_PORT_UNTIL_READY", 1) != 0;
  if (suppress_now && port_until_ready && g_state.fill.load(std::memory_order_relaxed) == 4 &&
      !g_state.n1_ready.load(std::memory_order_acquire)) {
    suppress_now = 0;
  }
  // B-323: a stylized counter-kill's frame (the white room, its lights and the parchment post chain): the game draws its
  // own scene, as above, unless BOTS_N1_COUNTERKILL=native (n1 draws it, B-345) or off (scene_feed.cpp).
  if (t_render_seq != 0 &&
      bots::counterkill::GameDrawsScene(suppress_now, g_state.fill.load(std::memory_order_relaxed),
                                        g_port_scene[t_render_seq % g_port_scene.size()].load(std::memory_order_acquire),
                                        bots::scenefeed::StylizedKillPortOn())) {
    suppress_now = 0;
    std::lock_guard lock(g_stats_mutex);
    ++g_stats.port_kill;
  }
  if (suppress_now == 2 && g_state.capture_frames.load(std::memory_order_relaxed) > 0) {
    g_state.capture_frames.fetch_sub(1, std::memory_order_relaxed);
    suppress_now = 0;
    capturing = true;
  }
  if (last_suppress == 2 && suppress_now != 2) answer_frames = 2;
  last_suppress = suppress_now;
  if (const int suppress = suppress_now) {
    // Mode 2 keeps the visibility work Render() does around its drawing: InitViews (sub_82BAD738, Render's first call
    // after the render-target allocation: per view frustum, distance and occlusion-history culling into the views'
    // visibility maps) and, at its end, sub_82BB1958, which for each visible primitive sets
    // PrimitiveSceneInfo +0xA4, Component->LastRenderTime (+0x1B0) and Owner->LastRenderTime (+0xEC) to the family's
    // CurrentWorldTime. Gameplay reads those (skeletal updates when not rendered, particle and LOD timers, AI
    // "recently rendered"), so mode 1 freezes them; mode 2 measures what keeping them costs.
    if (suppress == 2) {
      const auto start = std::chrono::steady_clock::now();
      PPCContext saved = ctx;
      t_suppressed_visibility = true;
      t_render_skipped = true;
      sub_82BAD738(ctx, base);
      t_render_skipped = false;
      t_suppressed_visibility = false;
      ctx = saved;
      ctx.r3.u64 = renderer;
      sub_82BB1958(ctx, base);
      ctx = saved;
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      std::lock_guard lock(g_stats_mutex);
      g_stats.visibility_ms += ms;
    }
    bool marker = g_state.fill.load(std::memory_order_relaxed) != 0 && t_render_seq != 0;
    if (marker) {
      PublishUnmaskedLights(base, renderer);
      EmitMarker(ctx, base, t_render_seq);
    }
    if (TraceBudget() > 0) REXLOG_INFO("hybrid trace: render suppressed, seq {}, marker {}", t_render_seq, marker);
    std::lock_guard lock(g_stats_mutex);
    ++g_stats.suppressed;
    if (marker) ++g_stats.markers;
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  // B-220: a tree-capture frame's scene is only read by the capture hook, n1 draws over it at the marker, so the
  // renderer doesn't draw it (kHybridCaptureBegin, hybrid_state.h). BOTS_HYBRID_CAPTURE_SKIP=0 draws it as before.
  static const bool capture_skip = EnvInt("BOTS_HYBRID_CAPTURE_SKIP", 1) != 0;
  const bool skip_scene = capture_skip && capturing && t_render_seq != 0 &&
                          g_state.fill.load(std::memory_order_relaxed) == 4 &&
                          !g_state.dual.load(std::memory_order_relaxed);
  if (skip_scene) {
    PPCContext saved = ctx;
    EmitMarker(ctx, base, bots::kHybridCaptureBegin);
    ctx = saved;
  }
  t_suppressed_visibility = answer_frames > 0;
  __imp__sub_82BB1E78(ctx, base);
  t_suppressed_visibility = false;
  if (answer_frames > 0) --answer_frames;
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  // Fill 3 overlays the camera's grid on the game's own scene, and dual render (or the tree capture) draws n1's copy
  // of it: the marker goes after the scene, before the HUD. A skipped capture scene always gets its marker (it ends
  // the skipping).
  const uint32_t fill_now = g_state.fill.load(std::memory_order_relaxed);
  const bool marker =
      (skip_scene || fill_now == 3 || (fill_now == 4 && (capturing || g_state.dual.load(std::memory_order_relaxed)))) &&
      t_render_seq != 0;
  if (marker) {
    PublishUnmaskedLights(base, renderer);
    EmitMarker(ctx, base, t_render_seq);
  }
  if (TraceBudget() > 0)
    REXLOG_INFO("hybrid trace: render by the game (suppress {}, capturing {}), seq {}, marker {}", suppress_now, capturing,
                t_render_seq, marker);
  std::lock_guard lock(g_stats_mutex);
  g_stats.render_ms += ms, ++g_stats.renders;
  if (marker) ++g_stats.markers;
}

// B-199 level preload. UE3 opens a cooked package's .xxx when it starts loading it (synchronously for a map,
// asynchronously for a streamed sublevel), so the open comes before the level is loaded, let alone visible. The opens
// reach the kernel through UE3's I/O function table (indirect calls to the NtCreateFile / NtOpenFile import thunks; the
// XAPI CreateFile wrappers sub_8332D5E0 and friends never see them), so the thunks' dispatch-table slots are pointed at
// a wrapper that notes the path and calls the import. The package's stem is queued for the renderer; with fill 4 it has n1
// load what it holds (hybrid_fill.cpp). BOTS_N1_PRELOAD=0 turns the queueing off; opens are logged either way.
namespace bots::hybrid {
namespace {
constexpr uint32_t kNtOpenFileThunk = 0x83740094, kNtCreateFileThunk = 0x837401D4;
PPCFunc* g_nt_open = nullptr;
PPCFunc* g_nt_create = nullptr;

// r5 (both calls): OBJECT_ATTRIBUTES { RootDirectory, ANSI_STRING* ObjectName, Attributes }.
void NotePackageOpen(PPCContext& ctx, uint8_t* base) {
  const uint32_t attrs = ctx.r5.u32;
  if (!Readable(attrs)) return;
  const uint32_t name = U32(base, attrs + 4);
  if (!Readable(name)) return;
  uint16_t len;
  std::memcpy(&len, Raw(base, name), 2);
  len = __builtin_bswap16(len);
  const uint32_t buf = U32(base, name + 4);
  if (len == 0 || len >= 260 || !buf || !Readable(buf & ~3u)) return;
  std::string_view path(reinterpret_cast<const char*>(Raw(base, buf)), len);
  bots::disc_error::NoteOpen(path);  // for the log, should a read fail (B-457)
  auto lower = [](char c) { return char(std::tolower(uint8_t(c))); };
  if (len <= 4 || path[len - 4] != '.' || lower(path[len - 3]) != 'x' || lower(path[len - 2]) != 'x' ||
      lower(path[len - 1]) != 'x')
    return;
  const size_t slash = path.find_last_of("\\/");
  std::string stem(path.substr(slash == std::string_view::npos ? 0 : slash + 1));
  stem.resize(stem.size() - 4);
  static const bool preload = EnvInt("BOTS_N1_PRELOAD", 1) != 0;
  const uint32_t k = g_state.opened.fetch_add(1, std::memory_order_relaxed);
  // Queued whatever the fill mode (it is set later, and can change); only an n1 renderer takes them.
  bool queued = false;
  if (preload) {
    std::lock_guard lock(g_state.package_mutex);
    if ((queued = g_state.packages.size() < 4096)) g_state.packages.push_back(stem);
  }
  REXLOG_INFO("preload: package open #{} {}{}", k, stem, queued ? "" : " (not queued)");
}
void NtOpenFileHook(PPCContext& __restrict ctx, uint8_t* base) {
  NotePackageOpen(ctx, base);
  g_nt_open(ctx, base);
}
void NtCreateFileHook(PPCContext& __restrict ctx, uint8_t* base) {
  NotePackageOpen(ctx, base);
  g_nt_create(ctx, base);
}
}  // namespace

// From OnPostLoadXexImage (before the guest runs), and again from the first game-thread hook in case the dispatch
// table wasn't ready then. Installs once.
void InstallOpenHooks() {
  // B-221: the mode comes from the environment, so it is known now. BOTS_N1_BOOT_SPREAD=0: read at the first scene, as before.
  static const bool early = EnvInt("BOTS_N1_BOOT_SPREAD", 1) != 0;
  if (early) InitFromEnv();
  static std::atomic<bool> installed{false};
  static std::mutex mutex;
  if (installed.load(std::memory_order_acquire)) return;
  std::lock_guard lock(mutex);
  if (installed.load(std::memory_order_relaxed)) return;
  auto* memory = rex::system::kernel_memory();
  if (!memory || !memory->HasAnyFunctionTable()) return;
  g_nt_open = rex::runtime::ResolveIndirectFunction(kNtOpenFileThunk);
  g_nt_create = rex::runtime::ResolveIndirectFunction(kNtCreateFileThunk);
  const bool ok = g_nt_open && g_nt_create && memory->SetFunction(kNtOpenFileThunk, NtOpenFileHook) &&
                  memory->SetFunction(kNtCreateFileThunk, NtCreateFileHook);
  installed.store(true, std::memory_order_release);
  REXLOG_INFO("preload: package-open hooks {}", ok ? "installed" : "NOT installed");
}
}  // namespace bots::hybrid
