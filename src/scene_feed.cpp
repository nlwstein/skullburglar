// Scene feed (research spike for a renderer that draws the UE3 scene itself instead of replaying the GPU stream).
//
// Reads, on the game thread once per frame, every primitive component attached to the renderer's scene (UE3's
// UPrimitiveComponent with a non-null SceneInfo) from the live object table, plus the player's camera, and writes
// one JSON file per frame. Every field is found by name through UE3's own reflection data (UProperty +0x64 Offset),
// so nothing below depends on a class layout except the object header and the reflection records themselves.
//
// Object layout (this build, as used elsewhere in src/): UObject +0x04 Index, +0x28 Outer, +0x2C Name (FName: index,
// number), +0x34 Class; UField +0x3C SuperField, +0x40 Next; UStruct +0x50 Children; UProperty +0x64 Offset;
// UBoolProperty +0x84 BitMask. FName::Names is a TArray<FNameEntry*> at 0x837F98A0, an entry's text at +8.
// The object table (UObject::GObjObjects, a TArray<UObject*>) is found once by scanning the image's data for an
// array whose entries' Index fields count up from 0.
//
// Commands (BOTS_EXEC / BOTS_EXEC_FILE; output under BOTS_SCENEFEED_DIR, default "scenefeed"):
//   scenefeed dump <frames> [every]  write frame_<n>.json for the next <frames> frames (every <every>th frame)
//   scenefeed time <frames> [cached] walk without writing and log the cost per stage; "cached" re-reads a primitive
//                                    list found by a full table walk every 64 frames (the incremental-tracking bound)
//   scenefeed census                 log every primitive component class: instances, attached, hidden, rendered
//   scenefeed draws <frames>         ask the native renderer to dump its next <frames> frames of draws (VS constants
//                                    and pass info) next to the JSON, for matching draws to primitives offline
//   scenefeed emitters <frames>      research: write each particle component's emitter instances raw (see DumpEmitters)
//
// JSON (one object per file):
//   frame, time (WorldInfo.TimeSeconds), real_time, host_us (steady clock, microseconds; the renderer's draw dumps
//   use the same clock), camera {location[3], rotation[3] (UE3 units, 65536 = 360 degrees: pitch, yaw, roll), fov
//   (horizontal, degrees), view[16], proj[16]}, primitives [ {kind, class, name (component path), owner, owner_class,
//   mesh, transform[16], materials[], bounds {origin[3], extent[3], radius}, hidden, rendered, last_render_time,
//   lod, bones[[16]...], emitters[...]} ], skeletons {mesh: {names[], parents[]}}, lights [...], fog [...], post {...}.
//   emitters (particle primitives only; one per FParticleEmitterInstance): {index, type (sprite, mesh, beam, trail or
//   other, from the LOD level's TypeDataModule class), type_class, vtable, emitter (ParticleEmitter path), material,
//   screen_alignment (EParticleScreenAlignment), local_space, sub_images [h, v], sub_uv_method, mesh, mesh_alignment,
//   override_material (mesh emitters only), mesh_rotation_offset (byte offset from the start of a mesh particle,
//   0 when mesh rotation is inactive), sub_uv_offset (byte offset of a particle's [ImageH, ImageV, Interp, Image2H,
//   Image2V], sub-UV emitters), location[3], active, max, stride, particles [[location 3, old_location 3, size 3,
//   rotation (radians), color 4 (linear RGBA), relative_time (0..1 of the lifetime), payload words...]]}.
//   A sprite particle's quad is centred on location (or old_location, depending on the material's motion blur);
//   a mesh particle's transform is translation(location) with the mesh emitter's rotation and size.
//   lights (every attached LightComponent: world lights and the ones DynamicLightEnvironments make for characters
//   and movers), fog (attached HeightFogComponent and FogVolumeDensityComponent): {class, name, props}, where props
//   holds every script property below ActorComponent, by name, as reflection describes it (see Members): for lights
//   LightToWorld (row 2, its Z axis, is the direction light travels: the owner's forward axis), Brightness, LightColor [R, G, B, A],
//   Radius, FalloffExponent, CastShadows, CastDynamicShadows, LightEnvironment, LightShadowMode, Inner/OuterConeAngle
//   (spot), LowerBrightness/LowerColor (sky), WorldSpaceIncidentLighting (spherical-harmonic environment lights).
//   Live n1 checks the light and mesh masks before applying the sun.
//   post: {chain [{class, name, props}] (the local player's PlayerPostProcess effects, e.g. SfUberPostProcessEffect,
//   SfGodRaysEffect, MaterialEffect), chain_name, current (LocalPlayer.CurrentPPInfo: LastSettings, the blended
//   PostProcessSettings the renderer uses, and LastVolumeUsed), world_default (WorldInfo.DefaultPostProcessSettings),
//   camera_settings / camera_override_alpha when the camera class has them}. Enum values are written by name.
//   Matrices are UE3 FMatrix as stored: 16 floats, row-major, row vectors (v' = v * M, translation in row 3).
//   World space is UE3's: left-handed, Z up, 1 unit = 1 cm by convention.
#include "scene_feed.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <deque>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "hybrid_state.h"
#include "live_mic.h"
#include "counterkill_port.h"
#include "material_slots.h"
#include "outline_flag.h"

namespace bots::scenefeed {
namespace {
uint8_t* g_base = nullptr;

uint8_t* Raw(uint32_t address) { return g_base + (uint64_t(address) + (address >= 0xE0000000u ? 0x1000u : 0u)); }
uint32_t U32(uint32_t address) {
  uint32_t v;
  std::memcpy(&v, Raw(address), 4);
  return __builtin_bswap32(v);
}
float F32(uint32_t address) { return std::bit_cast<float>(U32(address)); }
bool Readable(uint32_t address) { return address >= 0x40000000u && address < 0xA0000000u && !(address & 3); }
// Whether [address, address + size) is committed guest memory. Readable() only checks the address range; a pointer taken
// from a structure the engine is freeing (a chapter change) can point at unmapped pages, and reading those kills the
// process. Used for the pointers the live material path follows (mesh render data, parameter arrays).
bool Mapped(uint32_t address, uint32_t size) {
  if (!Readable(address) || uint64_t(address) + size > 0xA0000000ull) return false;
  auto* heap = rex::system::kernel_memory()->LookupHeap(address);
  rex::memory::HeapAllocationInfo info{};
  if (!heap || !heap->QueryRegionInfo(address, &info)) return false;
  return (info.state & rex::memory::kMemoryAllocationCommit) && info.protect &&
         uint64_t(address) + size <= uint64_t(info.base_address) + info.region_size;
}

constexpr uint32_t kNames = 0x837F98A0, kGEngine = 0x8380D380;
constexpr uint32_t kImageDataFrom = 0x83000000, kImageDataTo = 0x839C0000;

const char* NameText(uint32_t index) {
  const uint32_t names = U32(kNames);
  if (!Readable(names) || index >= U32(kNames + 4)) return "?";
  const uint32_t entry = U32(names + 4 * index);
  return Readable(entry) ? reinterpret_cast<const char*>(Raw(entry + 8)) : "?";
}

std::string ObjName(uint32_t object) {
  if (!Readable(object)) return "None";
  std::string out = NameText(U32(object + 0x2C));
  if (const uint32_t number = U32(object + 0x30)) out += "_" + std::to_string(number - 1);
  return out;
}

const char* ClassName(uint32_t object) {
  const uint32_t cls = Readable(object) ? U32(object + 0x34) : 0;
  return Readable(cls) ? NameText(U32(cls + 0x2C)) : "None";
}

// Package.Group.Object
std::string Path(uint32_t object) {
  if (!Readable(object)) return "";
  uint32_t chain[16];
  int n = 0;
  for (uint32_t o = object; Readable(o) && n < 16; o = U32(o + 0x28)) chain[n++] = o;
  std::string out;
  for (int i = n - 1; i >= 0; --i) {
    if (!out.empty()) out += '.';
    out += ObjName(chain[i]);
  }
  return out;
}

constexpr uint32_t kBoolMask = 0x84;  // UBoolProperty BitMask (the record is 0x88 bytes)

struct Field {
  uint32_t offset = 0xFFFFFFFF, mask = 0;
  bool ok() const { return offset != 0xFFFFFFFF; }
};

// A property of the class or its superclasses, by name.
Field FindProp(uint32_t cls, const char* name) {
  for (int depth = 0; Readable(cls) && depth < 16; cls = U32(cls + 0x3C), ++depth)
    for (uint32_t f = U32(cls + 0x50), n = 0; Readable(f) && n < 4096; f = U32(f + 0x40), ++n)
      if (!std::strcmp(NameText(U32(f + 0x2C)), name)) {
        Field out{U32(f + 0x64), 0};
        if (!std::strcmp(ClassName(f), "BoolProperty")) {
          out.mask = U32(f + kBoolMask);
        }
        return out;
      }
  return {};
}

bool ClassChainHas(uint32_t cls, const char* name) {
  for (int depth = 0; Readable(cls) && depth < 16; cls = U32(cls + 0x3C), ++depth)
    if (!std::strcmp(NameText(U32(cls + 0x2C)), name)) return true;
  return false;
}

enum class Kind : uint8_t { kNone, kStatic, kSkeletal, kBsp, kTerrain, kParticle, kDecal, kSpeedTree, kSprite, kOther };
const char* KindName(Kind k) {
  switch (k) {
    case Kind::kStatic: return "static";
    case Kind::kSkeletal: return "skeletal";
    case Kind::kBsp: return "bsp";
    case Kind::kTerrain: return "terrain";
    case Kind::kParticle: return "particle";
    case Kind::kDecal: return "decal";
    case Kind::kSpeedTree: return "speedtree";
    case Kind::kSprite: return "sprite";
    case Kind::kOther: return "other";
    default: return "none";
  }
}

// Non-primitive components the feed also reports: lights and fog.
enum class Extra : uint8_t { kNone, kLight, kFog };

struct ClassInfo {
  Kind kind = Kind::kNone;  // kNone: not a PrimitiveComponent
  Extra extra = Extra::kNone;
  const char* name = "";
  // Per-class property offsets the per-frame walk reads, looked up on first use (the same FindProp a Prop() call does).
  mutable Field attached, light_env;
  mutable bool attached_done = false, light_env_done = false;
};

// Offsets, resolved from the first instance of each class family seen.
struct Offsets {
  bool primitive = false, mesh = false, static_mesh = false, skeletal = false, particle = false, decal = false;
  Field scene_info, local_to_world, bounds, hidden_game, last_render_time, owner, cull_dist, cached_cull, materials,
      static_mesh_ref,
      forced_lod, skeletal_mesh_ref, space_bases, predicted_lod, template_ref, decal_material,
      special_highlight;  // B-277(e): SkeletalMeshComponent.bSpecialHighlight (the enemy outline)
  Field irrelevant_lights, cast_shadow, cast_dynamic_shadow;
  Field use_as_occluder, depth_priority, motion_blur_scale;
  Field owner_no_see, only_owner_see;  // suspect detector: view-owner-dependent hide flags of a primitive
  bool actor = false;
  Field actor_hidden;
  bool skel_asset = false;
  Field ref_skeleton, skel_materials;
};
Offsets g_off;
// Suspect detector state (see n1's suspect.rs): off with BOTS_N1_SUSPECT=0.
const bool g_suspect_on = [] {
  const char* v = std::getenv("BOTS_N1_SUSPECT");
  return !(v && v[0] == '0');
}();
uint32_t g_suspect_lines = 0;
std::unordered_set<uint32_t> g_suspect_seen;

std::unordered_map<uint32_t, ClassInfo> g_classes;

const ClassInfo& ClassifySlow(uint32_t cls);
const ClassInfo kNotAClass{};  // what ClassifySlow returns for a pointer that is not a live class (never cached)
// The class map lookup sits on the per-frame walk (every tracked component, every frame, plus the safety-net slice):
// a small direct-mapped memo in front of it. Map entries never move or go away, so the pointers stay valid.
const ClassInfo& Classify(uint32_t cls) {
  struct Slot {
    uint32_t cls = 0;
    const ClassInfo* info = nullptr;
  };
  static Slot memo[4096];
  Slot& slot = memo[((cls >> 2) ^ (cls >> 14)) & 4095];
  if (slot.info && slot.cls == cls) return *slot.info;
  const ClassInfo& info = ClassifySlow(cls);
  if (&info != &kNotAClass) slot.cls = cls, slot.info = &info;
  return info;
}

bool NotAClass(uint32_t cls);

const ClassInfo& ClassifySlow(uint32_t cls) {
  auto it = g_classes.find(cls);
  if (it != g_classes.end()) return it->second;
  // The per-frame checks read +0x34 of components that may have been freed since the last frame, so <cls> can be
  // garbage. Only a live UClass is classified (and cached); anything else is "not a component" (T480 runs crashed in
  // NameText and ClassChainHas on such pointers after chapter loads, with tracking off and on).
  if (NotAClass(cls)) return kNotAClass;
  ClassInfo info;
  info.name = Readable(cls) ? NameText(U32(cls + 0x2C)) : "None";
  if (ClassChainHas(cls, "LightComponent")) info.extra = Extra::kLight;
  else if (ClassChainHas(cls, "HeightFogComponent") || ClassChainHas(cls, "FogVolumeDensityComponent"))
    info.extra = Extra::kFog;
  if (ClassChainHas(cls, "PrimitiveComponent")) {
    if (ClassChainHas(cls, "SkeletalMeshComponent")) info.kind = Kind::kSkeletal;
    else if (ClassChainHas(cls, "StaticMeshComponent")) info.kind = Kind::kStatic;
    else if (ClassChainHas(cls, "ModelComponent")) info.kind = Kind::kBsp;
    else if (ClassChainHas(cls, "TerrainComponent")) info.kind = Kind::kTerrain;
    else if (ClassChainHas(cls, "ParticleSystemComponent")) info.kind = Kind::kParticle;
    else if (ClassChainHas(cls, "DecalComponent")) info.kind = Kind::kDecal;
    else if (ClassChainHas(cls, "SpeedTreeComponent")) info.kind = Kind::kSpeedTree;
    else if (ClassChainHas(cls, "SpriteComponent")) info.kind = Kind::kSprite;
    else info.kind = Kind::kOther;
    Offsets& o = g_off;
    if (!o.primitive) {
      o.primitive = true;
      o.scene_info = FindProp(cls, "SceneInfo");
      o.local_to_world = FindProp(cls, "LocalToWorld");
      o.bounds = FindProp(cls, "Bounds");
      o.cast_shadow = FindProp(cls, "CastShadow");
      o.cast_dynamic_shadow = FindProp(cls, "bCastDynamicShadow");
      o.use_as_occluder = FindProp(cls, "bUseAsOccluder");
      o.depth_priority = FindProp(cls, "DepthPriorityGroup");
      o.motion_blur_scale = FindProp(cls, "MotionBlurScale");
      o.hidden_game = FindProp(cls, "HiddenGame");
      o.last_render_time = FindProp(cls, "LastRenderTime");
      o.owner = FindProp(cls, "Owner");
      o.cull_dist = FindProp(cls, "CullDistance");
      o.cached_cull = FindProp(cls, "CachedCullDistance");
      o.owner_no_see = FindProp(cls, "bOwnerNoSee");
      o.only_owner_see = FindProp(cls, "bOnlyOwnerSee");
      REXLOG_INFO("scenefeed: PrimitiveComponent CullDistance +{:X} CachedCullDistance +{:X}", o.cull_dist.offset,
                  o.cached_cull.offset);
      REXLOG_INFO("scenefeed: PrimitiveComponent SceneInfo +{:X} LocalToWorld +{:X} Bounds +{:X} HiddenGame +{:X}/{:08X} "
                  "LastRenderTime +{:X} Owner +{:X}",
                  o.scene_info.offset, o.local_to_world.offset, o.bounds.offset, o.hidden_game.offset,
                  o.hidden_game.mask, o.last_render_time.offset, o.owner.offset);
    }
    if (!o.mesh && ClassChainHas(cls, "MeshComponent")) {
      o.mesh = true;
      o.materials = FindProp(cls, "Materials");
      REXLOG_INFO("scenefeed: MeshComponent Materials +{:X}", o.materials.offset);
    }
    if (!o.static_mesh && info.kind == Kind::kStatic) {
      o.static_mesh = true;
      o.static_mesh_ref = FindProp(cls, "StaticMesh");
      o.forced_lod = FindProp(cls, "ForcedLodModel");
      o.irrelevant_lights = FindProp(cls, "IrrelevantLights");
      REXLOG_INFO("scenefeed: StaticMeshComponent StaticMesh +{:X} ForcedLodModel +{:X}", o.static_mesh_ref.offset,
                  o.forced_lod.offset);
    }
    if (!o.skeletal && info.kind == Kind::kSkeletal) {
      o.skeletal = true;
      o.skeletal_mesh_ref = FindProp(cls, "SkeletalMesh");
      o.space_bases = FindProp(cls, "SpaceBases");
      o.predicted_lod = FindProp(cls, "PredictedLODLevel");
      o.special_highlight = FindProp(cls, "bSpecialHighlight");
      REXLOG_INFO("scenefeed: SkeletalMeshComponent SkeletalMesh +{:X} SpaceBases +{:X} PredictedLODLevel +{:X}",
                  o.skeletal_mesh_ref.offset, o.space_bases.offset, o.predicted_lod.offset);
    }
    if (!o.particle && info.kind == Kind::kParticle) {
      o.particle = true;
      o.template_ref = FindProp(cls, "Template");
    }
    if (!o.decal && info.kind == Kind::kDecal) {
      o.decal = true;
      o.decal_material = FindProp(cls, "DecalMaterial");
    }
  }
  return g_classes.emplace(cls, info).first->second;
}

// UObject::GObjObjects: {data, count, max} whose entries' Index (+0x04) equal their position.
uint32_t g_objects = 0;
bool Mapped(uint32_t address) { return address >= 0x40000000u && !(address & 3); }
bool FindObjectTable() {
  if (g_objects) return true;
  static int tries = 0;
  if (tries++ % 300) return false;  // a scan costs a few ms: retry every 300 calls
  // The engine object's Index field: where in the header the object's own table position sits.
  for (uint32_t a = kImageDataFrom; a + 12 <= kImageDataTo; a += 4) {
    const uint32_t data = U32(a), count = U32(a + 4), max = U32(a + 8);
    if (!Mapped(data) || count < 1000 || count > 4000000 || max < count || max > 8000000) continue;
    int good = 0;
    for (uint32_t i = 1; i < 64; ++i) {
      const uint32_t o = U32(data + 4 * i);
      if (!o) continue;
      if (!Mapped(o) || U32(o + 0x04) != i) {
        good = -1;
        break;
      }
      ++good;
    }
    if (good >= 32) {
      g_objects = a;
      REXLOG_INFO("scenefeed: object table at {:08X} ({} objects, data {:08X})", a, count, data);
      return true;
    }
  }
  const uint32_t e = U32(kGEngine);
  std::string words;
  for (uint32_t i = 0; i < 0x40; i += 4) words += fmt::format(" {:08X}", U32(e + i));
  REXLOG_WARN("scenefeed: object table not found; GEngine {:08X} header:{}", e, words);
  return false;
}

struct Camera {
  float location[3] = {};
  int32_t rotation[3] = {};
  float fov = 0;
  float view[16] = {}, proj[16] = {};
  bool ok = false;
};

void Mul(const float* a, const float* b, float* out) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      float s = 0;
      for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c];
      out[r * 4 + c] = s;
    }
}

// UE3's view and projection for a POV (FSceneView as ULocalPlayer::CalcSceneView builds it): ViewMatrix =
// Translation(-Location) * InverseRotation(Rotation) * axis swap (UE3 X forward, Y right, Z up -> view Z forward,
// X right, Y up); ProjectionMatrix = FPerspectiveMatrix(FOV/2, 1280, 720, near 10) with an infinite far plane.
void CameraMatrices(Camera& cam) {
  constexpr double k = 3.14159265358979323846 * 2 / 65536;
  const double p = cam.rotation[0] * k, y = cam.rotation[1] * k, r = cam.rotation[2] * k;
  const double sp = std::sin(p), cp = std::cos(p), sy = std::sin(y), cy = std::cos(y), sr = std::sin(r), cr = std::cos(r);
  // FRotationMatrix rows: X, Y, Z axes.
  const double m[3][3] = {{cp * cy, cp * sy, sp},
                          {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp},
                          {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp}};
  float t[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -cam.location[0], -cam.location[1], -cam.location[2], 1};
  float inv[16] = {};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) inv[i * 4 + j] = float(m[j][i]);
  inv[15] = 1;
  const float swap[16] = {0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1};
  float tmp[16];
  Mul(t, inv, tmp);
  Mul(tmp, swap, cam.view);
  const float half = float(cam.fov * 3.14159265358979323846 / 360), near_z = 10;
  std::memset(cam.proj, 0, sizeof(cam.proj));
  cam.proj[0] = 1 / std::tan(half);
  cam.proj[5] = 1280.0f / 720.0f / std::tan(half);
  cam.proj[10] = 1;  // infinite far plane (UE3 uses 1 - Z_PRECISION)
  cam.proj[11] = 1;
  cam.proj[14] = -near_z;
}

uint32_t Engine() { return U32(kGEngine); }

bool ReadCamera(Camera& cam, uint32_t& world_info_out) {
  static Field players, actor, player_camera, camera_cache;
  const uint32_t engine = Engine();
  if (!Readable(engine)) return false;
  if (!players.ok()) players = FindProp(U32(engine + 0x34), "GamePlayers");
  if (!players.ok() || !U32(engine + players.offset + 4)) return false;
  const uint32_t lp = U32(U32(engine + players.offset));
  if (!Readable(lp)) return false;
  if (!actor.ok()) actor = FindProp(U32(lp + 0x34), "Actor");
  const uint32_t pc = actor.ok() ? U32(lp + actor.offset) : 0;
  if (!Readable(pc)) return false;
  if (!player_camera.ok()) player_camera = FindProp(U32(pc + 0x34), "PlayerCamera");
  const uint32_t camera = player_camera.ok() ? U32(pc + player_camera.offset) : 0;
  static Field world_info;
  if (!world_info.ok()) world_info = FindProp(U32(pc + 0x34), "WorldInfo");
  world_info_out = world_info.ok() ? U32(pc + world_info.offset) : 0;
  if (!Readable(camera)) return false;
  if (!camera_cache.ok()) camera_cache = FindProp(U32(camera + 0x34), "CameraCache");
  if (!camera_cache.ok()) return false;
  const uint32_t pov = camera + camera_cache.offset + 4;  // TCameraCache {float TimeStamp; TPOV POV}
  for (int i = 0; i < 3; ++i) cam.location[i] = F32(pov + 4 * i);
  for (int i = 0; i < 3; ++i) cam.rotation[i] = int32_t(U32(pov + 12 + 4 * i));
  cam.fov = F32(pov + 24);
  CameraMatrices(cam);
  cam.ok = true;
  return true;
}

struct LiveComponent;
struct Primitive {
  uint32_t component;
  Kind kind;
  uint32_t index = 0;  // the component's UObject Index when found (AliveAt)
  // Caches for the per-frame walk: the class last seen on the component and its ClassInfo (Classify), and the
  // component's LiveState::components entry (that map is never erased from, so the pointer stays valid).
  uint32_t cls = 0;
  const ClassInfo* info = nullptr;
  LiveComponent* live = nullptr;
};

// The component's class, refreshed when the class pointer changed (a freed component's memory reused).
const ClassInfo& PrimClass(Primitive& p) {
  const uint32_t cls = U32(p.component + 0x34);
  if (cls != p.cls || !p.info) p.cls = cls, p.info = &Classify(cls);
  return *p.info;
}

// B-234: the per-frame walks touch about a thousand components, each a handful of cache lines scattered through guest
// memory, and the loop bodies are long enough that the CPU cannot overlap one component's misses with the next's.
// Prefetching a few components ahead hides most of that. BOTS_FEED_PREFETCH=0 (or BOTS_FEED_LEGACY=1) turns it off.
const bool g_prefetch = [] {
  for (const char* name : {"BOTS_FEED_PREFETCH", "BOTS_FEED_LEGACY"}) {
    const char* v = std::getenv(name);
    if (v && *v && (name[10] == 'P' ? *v == '0' : *v != '0')) return false;
  }
  return true;
}();
inline void Prefetch(uint32_t address) { __builtin_prefetch(Raw(address)); }
// The lines the walks read from a component: header (class, name, outer, index), and the primitive fields.
void PrefetchComponent(uint32_t c) {
  Prefetch(c);
  Prefetch(c + 0x34);
  for (const Field* f : {&g_off.scene_info, &g_off.hidden_game, &g_off.bounds, &g_off.local_to_world, &g_off.cull_dist,
                         &g_off.cached_cull, &g_off.materials, &g_off.owner, &g_off.static_mesh_ref,
                         &g_off.skeletal_mesh_ref})
    if (f->ok()) Prefetch(c + f->offset);
  if (g_off.local_to_world.ok()) Prefetch(c + g_off.local_to_world.offset + 60);
  if (g_off.bounds.ok()) Prefetch(c + g_off.bounds.offset + 27);
}
// The object table's entry for the component (AliveAt reads it).
void PrefetchEntry(uint32_t index) {
  if (g_objects) Prefetch(U32(g_objects) + 4 * index);
}
// The owning actor's bHidden word, once the component's own lines have arrived.
void PrefetchOwner(uint32_t c) {
  if (!g_off.owner.ok() || !g_off.actor_hidden.ok()) return;
  const uint32_t owner = U32(c + g_off.owner.offset);
  if (Readable(owner)) Prefetch(owner + g_off.actor_hidden.offset);
}

// Remove the entries <gone> says to, keeping order (std::erase_if, but the predicate may update the entry's caches).
// <ahead>(entry) runs on the entry kAhead places later before each test, to prefetch.
template <typename T, typename F, typename A>
void DropIf(std::vector<T>& v, F gone, A ahead) {
  constexpr size_t kAhead = 8;
  size_t n = 0;
  for (size_t i = 0; i < v.size(); ++i) {
    if (g_prefetch && i + kAhead < v.size()) ahead(v[i + kAhead]);
    if (!gone(v[i])) {
      if (n != i) v[n] = v[i];
      ++n;
    }
  }
  v.resize(n);
}
template <typename T, typename F>
void DropIf(std::vector<T>& v, F gone) {
  size_t n = 0;
  for (size_t i = 0; i < v.size(); ++i)
    if (!gone(v[i])) {
      if (n != i) v[n] = v[i];
      ++n;
    }
  v.resize(n);
}

struct Times {
  double enumerate = 0, extract = 0, json = 0, write = 0;
  uint32_t primitives = 0, objects = 0;
};

// Lights and fog components attached to the world (ActorComponent.bAttached), found by the same walk.
struct Extras {
  std::vector<uint32_t> lights, fog;
  std::vector<uint32_t> decals;  // B-228: every DecalComponent, attached or not (they never get a SceneInfo)
};
Extras g_extras;

bool Attached(uint32_t component, const ClassInfo& info, uint32_t cls) {
  if (!info.attached_done) info.attached_done = true, info.attached = FindProp(cls, "bAttached");
  return info.attached.ok() && (U32(component + info.attached.offset) & info.attached.mask);
}
bool Attached(uint32_t component) {
  const uint32_t cls = U32(component + 0x34);
  return Attached(component, Classify(cls), cls);
}

// Every attached primitive component in the object table.
void Enumerate(std::vector<Primitive>& out, Times& t) {
  out.clear();
  g_extras.lights.clear();
  g_extras.fog.clear();
  g_extras.decals.clear();
  if (!FindObjectTable()) return;
  const uint32_t data = U32(g_objects), count = U32(g_objects + 4);
  t.objects = count;
  uint32_t last_cls = 0;
  const ClassInfo* last = nullptr;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t o = U32(data + 4 * i);
    if (!o) continue;
    const uint32_t cls = U32(o + 0x34);
    if (cls != last_cls) last_cls = cls, last = &Classify(cls);
    if (last->extra != Extra::kNone) {
      if (Attached(o)) (last->extra == Extra::kLight ? g_extras.lights : g_extras.fog).push_back(o);
      continue;
    }
    if (last->kind == Kind::kNone) continue;
    if (last->kind == Kind::kDecal) {
      g_extras.decals.push_back(o);
      continue;
    }
    if (!g_off.scene_info.ok() || !U32(o + g_off.scene_info.offset)) continue;  // not attached to a scene
    out.push_back({o, last->kind, i});
  }
}

// JSON has no NaN or infinity (skeletal SpaceBases hold NaN for bones a LOD doesn't update): write null.
void Float(std::string& s, bool comma, float v) {
  if (comma) s += ',';
  if (std::isfinite(v))
    fmt::format_to(std::back_inserter(s), "{:.7g}", v);
  else
    s += "null";
}
void Floats(std::string& s, uint32_t address, int n) {
  s += '[';
  for (int i = 0; i < n; ++i) Float(s, i, F32(address + 4 * i));
  s += ']';
}
void FloatsHost(std::string& s, const float* v, int n) {
  s += '[';
  for (int i = 0; i < n; ++i) Float(s, i, v[i]);
  s += ']';
}
void Str(std::string& s, std::string_view v) {
  s += '"';
  for (char c : v) {
    if (c == '"' || c == '\\') s += '\\';
    if (uint8_t(c) >= 0x20) s += c;
  }
  s += '"';
}

// FMeshBone stride in SkeletalMesh.RefSkeleton (declared array<int> in script; the native element is larger).
// Found once: the stride at which every entry's name is a valid FName index and its parent index is in range.
uint32_t g_bone_stride = 0, g_bone_parent = 0;

void Skeleton(std::string& s, uint32_t mesh) {
  if (!g_off.ref_skeleton.ok()) return;
  const uint32_t data = U32(mesh + g_off.ref_skeleton.offset), count = U32(mesh + g_off.ref_skeleton.offset + 4);
  if (!Readable(data) || !count || count > 1024) return;
  const uint32_t name_count = U32(kNames + 4);
  if (!g_bone_stride) {
    for (uint32_t stride = 16; stride <= 128 && !g_bone_stride; stride += 4)
      for (uint32_t parent = 8; parent + 4 <= stride && !g_bone_stride; parent += 4) {
        bool ok = U32(data + parent) == 0;  // the root is its own parent (0)
        for (uint32_t b = 1; b < count && ok; ++b)
          ok = U32(data + b * stride) < name_count && U32(data + b * stride + parent) < b;
        if (ok && count > 4) g_bone_stride = stride, g_bone_parent = parent;
      }
    REXLOG_INFO("scenefeed: FMeshBone stride {} parent +{} (from {} bones)", g_bone_stride, g_bone_parent, count);
    if (!g_bone_stride) return;
  }
  s += "{\"names\":[";
  for (uint32_t b = 0; b < count; ++b) {
    if (b) s += ',';
    Str(s, NameText(U32(data + b * g_bone_stride)));
  }
  s += "],\"parents\":[";
  for (uint32_t b = 0; b < count; ++b)
    fmt::format_to(std::back_inserter(s), "{}{}", b ? "," : "", int32_t(U32(data + b * g_bone_stride + g_bone_parent)));
  s += "]}";
}

bool IsObject(uint32_t p);
bool AliveAt(uint32_t o, uint32_t index);

// A property of <object>'s class by name, cached per (class, name).
Field Prop(uint32_t object, const char* name) {
  static std::unordered_map<uint64_t, Field> cache;
  const uint32_t cls = U32(object + 0x34);
  const uint64_t key = (uint64_t(cls) << 32) ^ std::hash<std::string_view>{}(name);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  return cache.emplace(key, FindProp(cls, name)).first->second;
}
uint32_t PropU32(uint32_t object, const char* name, uint32_t fallback = 0) {
  const Field f = Prop(object, name);
  return f.ok() ? U32(object + f.offset) : fallback;
}
// Prop() for a per-frame call site that nearly always sees one class: a one-entry cache in front of the map (which
// hashes the name string on every call). Declare the site static next to the call.
struct PropSite {
  uint32_t cls = 0;
  bool set = false;
  Field field;
};
Field Prop(PropSite& site, uint32_t object, const char* name) {
  const uint32_t cls = U32(object + 0x34);
  if (!site.set || site.cls != cls) site.field = Prop(object, name), site.cls = cls, site.set = true;
  return site.field;
}
uint32_t PropU32(PropSite& site, uint32_t object, const char* name) {
  const Field f = Prop(site, object, name);
  return f.ok() ? U32(object + f.offset) : 0;
}
bool PropBool(uint32_t object, const char* name) {
  const Field f = Prop(object, name);
  return f.ok() && (U32(object + f.offset) & f.mask);
}
uint8_t PropByte(uint32_t object, const char* name) {
  const Field f = Prop(object, name);
  return f.ok() ? *Raw(object + f.offset) : 0;
}

// Every script property of an object (or struct) as JSON, from the reflection records alone. UProperty: +0x44
// ArrayDim, +0x48 ElementSize, +0x64 Offset; the subclass's first field (+0x84) is UBoolProperty BitMask,
// UStructProperty Struct, UObjectProperty PropertyClass, UArrayProperty Inner or UByteProperty Enum (UEnum: +0x44
// Names, a TArray<FName>). Vector, Vector2D, Rotator, Color, LinearColor and Matrix are written as arrays (Color as
// [R, G, B, A] bytes); other structs as objects; dynamic arrays up to 64 elements. Properties of <stop> and its
// superclasses are left out.
void Value(std::string& s, uint32_t prop, uint32_t address, int depth);

void Members(std::string& s, uint32_t structure, uint32_t address, int depth, const char* stop = "Object") {
  s += '{';
  bool first = true;
  for (int level = 0; Readable(structure) && level < 16; structure = U32(structure + 0x3C), ++level) {
    if (!std::strcmp(NameText(U32(structure + 0x2C)), stop)) break;
    for (uint32_t f = U32(structure + 0x50), n = 0; Readable(f) && n < 4096; f = U32(f + 0x40), ++n) {
      if (!std::strstr(ClassName(f), "Property")) continue;
      if (!first) s += ',';
      first = false;
      Str(s, NameText(U32(f + 0x2C)));
      s += ':';
      const uint32_t dim = U32(f + 0x44), size = U32(f + 0x48), at = address + U32(f + 0x64);
      if (dim > 1 && dim <= 64) {
        s += '[';
        for (uint32_t k = 0; k < dim; ++k) {
          if (k) s += ',';
          Value(s, f, at + k * size, depth);
        }
        s += ']';
      } else {
        Value(s, f, at, depth);
      }
    }
  }
  s += '}';
}

void Value(std::string& s, uint32_t prop, uint32_t address, int depth) {
  const std::string_view type = ClassName(prop);
  const uint32_t sub = U32(prop + 0x84);
  if (type == "FloatProperty") {
    Float(s, false, F32(address));
  } else if (type == "IntProperty") {
    fmt::format_to(std::back_inserter(s), "{}", int32_t(U32(address)));
  } else if (type == "BoolProperty") {
    s += (U32(address) & sub) ? "true" : "false";
  } else if (type == "ByteProperty") {
    const uint8_t v = *Raw(address);
    const uint32_t names = IsObject(sub) ? U32(sub + 0x44) : 0;
    if (Readable(names) && v < U32(sub + 0x48)) Str(s, NameText(U32(names + 8 * v)));  // enum value name
    else fmt::format_to(std::back_inserter(s), "{}", v);
  } else if (type == "NameProperty") {
    Str(s, NameText(U32(address)));
  } else if (type == "ObjectProperty" || type == "ComponentProperty" || type == "ClassProperty") {
    const uint32_t o = U32(address);
    if (IsObject(o)) Str(s, Path(o));
    else s += "null";
  } else if (type == "StrProperty") {
    const uint32_t data = U32(address), n = U32(address + 4);
    std::string text;
    for (uint32_t k = 0; Readable(data & ~3u) && k + 1 < n && k < 256; ++k) {
      const uint16_t c = uint16_t(__builtin_bswap16(*reinterpret_cast<const uint16_t*>(Raw(data + 2 * k))));
      text += c < 0x80 ? char(c) : '?';
    }
    Str(s, text);
  } else if (type == "StructProperty" && Readable(sub) && depth < 6) {
    const std::string_view name = NameText(U32(sub + 0x2C));
    auto members = [&](std::initializer_list<const char*> names) {
      s += '[';
      bool first = true;
      for (const char* m : names) {
        const Field f = FindProp(sub, m);
        if (!first) s += ',';
        first = false;
        if (!f.ok()) s += "null";
        else if (name == "Color") fmt::format_to(std::back_inserter(s), "{}", *Raw(address + f.offset));
        else if (name == "Rotator") fmt::format_to(std::back_inserter(s), "{}", int32_t(U32(address + f.offset)));
        else Float(s, false, F32(address + f.offset));
      }
      s += ']';
    };
    if (name == "Vector") members({"X", "Y", "Z"});
    else if (name == "Vector2D") members({"X", "Y"});
    else if (name == "Rotator") members({"Pitch", "Yaw", "Roll"});
    else if (name == "Color" || name == "LinearColor") members({"R", "G", "B", "A"});
    else if (name == "Matrix") Floats(s, address, 16);
    else Members(s, sub, address, depth + 1);
  } else if (type == "ArrayProperty" && Readable(sub) && depth < 6) {
    const uint32_t data = U32(address), n = U32(address + 4), size = U32(sub + 0x48);
    s += '[';
    for (uint32_t k = 0; Readable(data) && k < n && k < 64 && size && size <= 0x1000; ++k) {
      if (k) s += ',';
      Value(s, sub, data + k * size, depth + 1);
    }
    s += ']';
  } else {
    s += "null";  // delegates, interfaces, native pointers, maps
  }
}

// One object: {class, name (path), props {...}}.
void ObjectJson(std::string& s, uint32_t object, const char* stop) {
  fmt::format_to(std::back_inserter(s), "{{\"class\":\"{}\",\"name\":", ClassName(object));
  Str(s, Path(object));
  s += ",\"props\":";
  Members(s, U32(object + 0x34), object, 0, stop);
  s += '}';
}

// The UProperty record of <object>'s property <name> (0 if none).
uint32_t PropRecord(uint32_t object, const char* name) {
  for (uint32_t cls = U32(object + 0x34), depth = 0; Readable(cls) && depth < 16; cls = U32(cls + 0x3C), ++depth)
    for (uint32_t f = U32(cls + 0x50), n = 0; Readable(f) && n < 4096; f = U32(f + 0x40), ++n)
      if (!std::strcmp(NameText(U32(f + 0x2C)), name)) return f;
  return 0;
}

// ,"<key>":<object.name> when the object has that property.
void NamedValue(std::string& s, const char* key, uint32_t object, const char* name) {
  if (!IsObject(object)) return;
  const uint32_t f = PropRecord(object, name);
  if (!f) return;
  fmt::format_to(std::back_inserter(s), ",\"{}\":", key);
  Value(s, f, object + U32(f + 0x64), 0);
}

// The light properties the live renderer reads; dumping every property of every light costs milliseconds a frame.
constexpr const char* kLiveLightProps[] = {
    "LightToWorld", "Brightness", "LightColor", "LightGuid", "LightAffectsClassification", "LightingChannels",
    "UseDirectLightMap", "LowerBrightness", "LowerColor", "WorldSpaceIncidentLighting", "LightEnvironment",
    "bEnabled", "Radius", "FalloffExponent", "InnerConeAngle", "OuterConeAngle", "CastShadows",
    "CastDynamicShadows", "LightShadowMode", "bUseVolumes",
    // B-205: the rest of the shadow light (B-189 modulated shadows).
    "ModShadowColor", "ModShadowFadeoutExponent", "ShadowFalloffExponent", "MinShadowFalloffRadius"};

// One light as ObjectJson writes it, with only kLiveLightProps (property records cached per class).
void CompactLightJson(std::string& s, uint32_t light) {
  static std::unordered_map<uint32_t, std::vector<uint32_t>> records;
  auto [it, fresh] = records.try_emplace(U32(light + 0x34));
  if (fresh)
    for (const char* name : kLiveLightProps)
      if (const uint32_t f = PropRecord(light, name)) it->second.push_back(f);
  // No "name": the renderer keys lights by their LightEnvironment, and Path() is the costly part.
  fmt::format_to(std::back_inserter(s), "{{\"class\":\"{}\",\"props\":{{", ClassName(light));
  bool first = true;
  for (const uint32_t f : it->second) {
    if (!first) s += ',';
    first = false;
    const char* name = NameText(U32(f + 0x2C));
    Str(s, name);
    s += ':';
    if (!std::strcmp(name, "LightingChannels")) {
      static const Field st = FindProp(U32(f + 0x84), "Static"), dy = FindProp(U32(f + 0x84), "Dynamic");
      static const Field initialized = FindProp(U32(f + 0x84), "bInitialized");
      const uint32_t at = light + U32(f + 0x64);
      fmt::format_to(std::back_inserter(s), "{{\"Static\":{},\"Dynamic\":{},\"Mask\":{}}}",
                     st.ok() && (U32(at + st.offset) & st.mask), dy.ok() && (U32(at + dy.offset) & dy.mask),
                     U32(at) & ~initialized.mask);
    } else {
      Value(s, f, light + U32(f + 0x64), 0);
    }
  }
  s += "}}";
}

// Lights, fog and post-processing for the frame (see the format notes at the top). `live`: the renderer's cut: only
// the light properties it reads, and fog and post only when `fog_post` (they rarely change).
void LightsPostJson(std::string& s, uint32_t world_info, bool live = false, bool fog_post = true) {
  s += ",\"lights\":[";
  bool first = true;
  for (uint32_t l : g_extras.lights) {
    if (!IsObject(l)) continue;
    // The renderer skips baked or disabled level point and spot lights (the lightmaps have them): leave them out.
    if (live && !IsObject(PropU32(l, "LightEnvironment"))) {
      const std::string_view cls = ClassName(l);
      if ((cls == "PointLightComponent" || cls == "SpotLightComponent") &&
          (!PropBool(l, "bEnabled") || PropBool(l, "UseDirectLightMap") ||
           PropByte(l, "LightAffectsClassification") == 2 /* LAC_STATIC_AFFECTING */))
        continue;
    }
    if (!first) s += ",\n";
    first = false;
    if (live) CompactLightJson(s, l);
    else ObjectJson(s, l, "ActorComponent");
  }
  s += ']';
  if (!fog_post) return;
  s += ",\"fog\":[";
  first = true;
  for (uint32_t f : g_extras.fog) {
    if (!IsObject(f)) continue;
    if (!first) s += ",\n";
    first = false;
    ObjectJson(s, f, "ActorComponent");
  }
  s += "],\"post\":{\"chain\":[";
  const uint32_t engine = Engine();
  const uint32_t players = IsObject(engine) ? PropRecord(engine, "GamePlayers") : 0;
  const uint32_t lp = players && U32(engine + U32(players + 0x64) + 4) ? U32(U32(engine + U32(players + 0x64))) : 0;
  const uint32_t chain = IsObject(lp) ? PropU32(lp, "PlayerPostProcess") : 0;
  if (IsObject(chain)) {
    const Field effects = Prop(chain, "Effects");
    const uint32_t data = effects.ok() ? U32(chain + effects.offset) : 0, n = effects.ok() ? U32(chain + effects.offset + 4) : 0;
    first = true;
    for (uint32_t i = 0; Readable(data) && i < n && i < 32; ++i) {
      const uint32_t e = U32(data + 4 * i);
      if (!IsObject(e)) continue;
      if (!first) s += ",\n";
      first = false;
      ObjectJson(s, e, "Object");
    }
  }
  s += ']';
  if (IsObject(chain)) {
    s += ",\"chain_name\":";
    Str(s, Path(chain));
  }
  NamedValue(s, "current", lp, "CurrentPPInfo");
  const uint32_t pc = IsObject(lp) ? PropU32(lp, "Actor") : 0;
  const uint32_t camera = IsObject(pc) ? PropU32(pc, "PlayerCamera") : 0;
  NamedValue(s, "camera_override_alpha", camera, "CamOverridePostProcessAlpha");
  NamedValue(s, "camera_settings", camera, "CamPostProcessSettings");
  NamedValue(s, "world_default", world_info, "DefaultPostProcessSettings");
  s += '}';
}

// FParticleEmitterInstance (native, this build; found by dumping instances and matching the sprite vertex data):
//   +0x00 vtable, +0x10 CurrentLODLevel (UParticleLODLevel), +0x20 Location (FVector), +0x30 ParticleData,
//   +0x34 ParticleIndices (WORD[]), +0xC0 ParticleStride, +0xC4 ActiveParticles, +0xC8 MaxActiveParticles,
//   +0x130 the material the emitter draws with. Particles: ParticleData + ParticleIndices[i] * ParticleStride for
//   i < ActiveParticles. FBaseParticle (0x80 bytes): +0x00 OldLocation, +0x0C RelativeTime, +0x10 Location,
//   +0x1C OneOverMaxLifetime, +0x20 BaseVelocity, +0x2C Rotation, +0x30 Velocity, +0x3C BaseRotationRate,
//   +0x40 BaseSize, +0x4C RotationRate, +0x50 Size, +0x5C Flags, +0x60 Color (FLinearColor), +0x70 BaseColor;
//   module payloads follow from +0x80.
//   +0xB8 SubUVDataOffset: byte offset in a particle of the sub-UV payload [RandomImageTime, ImageH, ImageV, Interp,
//   Image2H, Image2V] (found by matching each sub-UV emitter's payload words; it sits after the module payloads, so
//   its place differs per emitter).
constexpr uint32_t kEmitLod = 0x10, kEmitLocation = 0x20, kEmitData = 0x30, kEmitIndices = 0x34, kEmitSubUV = 0xB8,
                   kEmitStride = 0xC0, kEmitActive = 0xC4, kEmitMax = 0xC8, kEmitMaterial = 0x130;

// Byte offset in a particle of its sub-UV frame data [ImageH, ImageV, Interp, Image2H, Image2V], or 0 when the
// instance's SubUVDataOffset is out of range.
uint32_t SubUVFrameOffset(uint32_t inst, uint32_t stride) {
  const uint32_t o = U32(inst + kEmitSubUV);
  return o >= 0x80 && !(o & 3) && o + 4 + 5 * 4 <= stride ? o + 4 : 0;
}

// FParticleMeshEmitterInstance::GetDynamicData copies MeshRotationActive and MeshRotationOffset.
// RequiredBytes puts the Euler vector after the other payloads.
constexpr uint32_t kEmitMeshRotationActive = 0x140, kEmitMeshRotationOffset = 0x144;

uint32_t MeshRotationOffset(uint32_t inst, uint32_t stride) {
  if (stride < 0x80 + 3 * 4 || !U32(inst + kEmitMeshRotationActive)) return 0;
  const uint32_t o = U32(inst + kEmitMeshRotationOffset);
  return o >= 0x80 && !(o & 3) && o <= stride - 3 * 4 ? o : 0;
}

// EParticleAxisLock of an LOD level's OrientationAxisLock module (the engine keeps the last enabled one it finds in
// Modules), 0 (EPAL_NONE) without one. Locked sprites lie in a fixed plane (EPAL_X..EPAL_NEGATIVE_Z: flat glows and
// scorch cards) or turn only about an axis (EPAL_ROTATE_*), instead of facing the camera.
uint32_t LockAxis(uint32_t lod) {
  const Field modules = Prop(lod, "Modules");
  if (!modules.ok()) return 0;
  const uint32_t data = U32(lod + modules.offset), n = U32(lod + modules.offset + 4);
  uint32_t lock = 0;
  for (uint32_t i = 0; Readable(data) && i < n && i < 64; ++i) {
    const uint32_t m = U32(data + 4 * i);
    if (!IsObject(m) || std::strcmp(ClassName(m), "ParticleModuleOrientationAxisLock")) continue;
    const Field enabled = Prop(m, "bEnabled");
    if (enabled.ok() && !(U32(m + enabled.offset) & enabled.mask)) continue;
    lock = PropByte(m, "LockAxisFlags");
  }
  return lock;
}

void Emitters(std::string& s, uint32_t component) {
  static Field instances;
  if (!instances.ok()) instances = FindProp(U32(component + 0x34), "EmitterInstances");
  if (!instances.ok()) return;
  const uint32_t data = U32(component + instances.offset), n = U32(component + instances.offset + 4);
  s += ",\"emitters\":[";
  bool first = true;
  for (uint32_t i = 0; Readable(data) && i < n && i < 64; ++i) {
    const uint32_t inst = U32(data + 4 * i);
    if (!Readable(inst)) continue;
    const uint32_t lod = U32(inst + kEmitLod);
    if (!IsObject(lod)) continue;
    const uint32_t required = PropU32(lod, "RequiredModule"), type_data = PropU32(lod, "TypeDataModule");
    const char* type = "sprite";
    std::string type_class = IsObject(type_data) ? ClassName(type_data) : "";
    if (type_class.find("Mesh") != std::string::npos) type = "mesh";
    else if (type_class.find("Beam") != std::string::npos) type = "beam";
    else if (type_class.find("Trail") != std::string::npos) type = "trail";
    else if (!type_class.empty()) type = "other";
    const uint32_t active = U32(inst + kEmitActive), stride = U32(inst + kEmitStride);
    if (!first) s += ',';
    first = false;
    fmt::format_to(std::back_inserter(s), "{{\"index\":{},\"type\":\"{}\",\"type_class\":\"{}\",\"vtable\":{},"
                   "\"emitter\":", i, type, type_class, U32(inst));
    Str(s, Path(U32(lod + 0x28)));  // the LOD level's outer: the ParticleEmitter
    const uint32_t material = U32(inst + kEmitMaterial);
    s += ",\"material\":";
    Str(s, IsObject(material) ? Path(material) : (IsObject(required) ? Path(PropU32(required, "Material")) : ""));
    if (IsObject(required))
      fmt::format_to(std::back_inserter(s),
                     ",\"screen_alignment\":{},\"local_space\":{},\"sub_images\":[{},{}],\"sub_uv_method\":{}",
                     PropByte(required, "ScreenAlignment"), PropBool(required, "bUseLocalSpace"),
                     int32_t(PropU32(required, "SubImages_Horizontal", 1)),
                     int32_t(PropU32(required, "SubImages_Vertical", 1)), PropByte(required, "InterpolationMethod"));
    if (const uint32_t lock = LockAxis(lod)) fmt::format_to(std::back_inserter(s), ",\"lock_axis\":{}", lock);
    if (IsObject(required) && PropBool(required, "bUseMaxDrawCount"))
      fmt::format_to(std::back_inserter(s), ",\"max_draw_count\":{}", int32_t(PropU32(required, "MaxDrawCount")));
    if (IsObject(type_data) && std::string_view(type) == "mesh") {
      s += ",\"mesh\":";
      Str(s, Path(PropU32(type_data, "Mesh")));
      fmt::format_to(std::back_inserter(s),
                     ",\"mesh_alignment\":{},\"override_material\":{},\"mesh_rotation_offset\":{}",
                     PropByte(type_data, "MeshAlignment"), PropBool(type_data, "bOverrideMaterial"),
                     stride <= 0x1000 ? MeshRotationOffset(inst, stride) : 0);
    }
    s += ",\"location\":";
    Floats(s, inst + kEmitLocation, 3);
    if (const uint32_t sub = stride >= 0x80 && stride <= 0x1000 ? SubUVFrameOffset(inst, stride) : 0)
      fmt::format_to(std::back_inserter(s), ",\"sub_uv_offset\":{}", sub);
    fmt::format_to(std::back_inserter(s), ",\"active\":{},\"max\":{},\"stride\":{},\"particles\":[", active,
                   U32(inst + kEmitMax), stride);
    const uint32_t pdata = U32(inst + kEmitData), pindex = U32(inst + kEmitIndices);
    if (Readable(pdata) && Readable(pindex & ~3u) && stride >= 0x80 && stride <= 0x1000 && active <= 4096) {
      for (uint32_t k = 0; k < active; ++k) {
        const uint16_t slot = uint16_t(__builtin_bswap16(*reinterpret_cast<const uint16_t*>(Raw(pindex + 2 * k))));
        const uint32_t p = pdata + slot * stride;
        if (k) s += ',';
        // [location 3, old_location 3, size 3, rotation, color 4, relative_time, payload...]
        s += '[';
        for (uint32_t off : {0x10u, 0x14u, 0x18u, 0x00u, 0x04u, 0x08u, 0x50u, 0x54u, 0x58u, 0x2Cu, 0x60u, 0x64u, 0x68u,
                             0x6Cu, 0x0Cu})
          Float(s, off != 0x10u, F32(p + off));
        for (uint32_t off = 0x80; off < stride; off += 4) Float(s, true, F32(p + off));
        s += ']';
      }
    }
    s += "]}";
  }
  s += "]";
}

// A material as n1 names it: the first cooked material up its Parent chain, plus the run-time instances' parameters.
std::string MaterialPath(uint32_t m, bool params = false, bool* runtime = nullptr);

std::string FrameJson(uint32_t frame, const Camera& cam, uint32_t world_info, const std::vector<Primitive>& prims,
                      int64_t host_us) {
  static Field time_seconds, real_time;
  if (Readable(world_info) && !time_seconds.ok()) {
    time_seconds = FindProp(U32(world_info + 0x34), "TimeSeconds");
    real_time = FindProp(U32(world_info + 0x34), "RealTimeSeconds");
  }
  const float now = time_seconds.ok() && Readable(world_info) ? F32(world_info + time_seconds.offset) : 0;
  std::string s;
  s.reserve(1 << 20);
  fmt::format_to(std::back_inserter(s), "{{\"frame\":{},\"time\":{:.4f},\"real_time\":{:.4f},\"host_us\":{},", frame,
                 now, real_time.ok() && Readable(world_info) ? F32(world_info + real_time.offset) : 0.f, host_us);
  s += "\"camera\":{";
  if (cam.ok) {
    s += "\"location\":";
    FloatsHost(s, cam.location, 3);
    fmt::format_to(std::back_inserter(s), ",\"rotation\":[{},{},{}],\"fov\":{:.5g},\"view\":", cam.rotation[0],
                   cam.rotation[1], cam.rotation[2], cam.fov);
    FloatsHost(s, cam.view, 16);
    s += ",\"proj\":";
    FloatsHost(s, cam.proj, 16);
  }
  s += "},\"primitives\":[\n";
  std::unordered_map<uint32_t, bool> skeletons;
  bool first = true;
  for (const Primitive& p : prims) {
    const uint32_t c = p.component;
    if (!first) s += ",\n";
    first = false;
    fmt::format_to(std::back_inserter(s), "{{\"kind\":\"{}\",\"class\":\"{}\",\"name\":", KindName(p.kind),
                   ClassName(c));
    Str(s, Path(c));
    const uint32_t owner = g_off.owner.ok() ? U32(c + g_off.owner.offset) : 0;
    s += ",\"owner\":";
    Str(s, Readable(owner) ? ObjName(owner) : "");
    s += ",\"owner_class\":";
    Str(s, Readable(owner) ? ClassName(owner) : "");
    uint32_t mesh = 0;
    if (p.kind == Kind::kStatic && g_off.static_mesh_ref.ok()) mesh = U32(c + g_off.static_mesh_ref.offset);
    if (p.kind == Kind::kSkeletal && g_off.skeletal_mesh_ref.ok()) mesh = U32(c + g_off.skeletal_mesh_ref.offset);
    if (p.kind == Kind::kParticle && g_off.template_ref.ok()) mesh = U32(c + g_off.template_ref.offset);
    s += ",\"mesh\":";
    Str(s, Path(mesh));
    s += ",\"transform\":";
    Floats(s, c + g_off.local_to_world.offset, 16);
    s += ",\"materials\":[";
    if (g_off.materials.ok() && (p.kind == Kind::kStatic || p.kind == Kind::kSkeletal)) {
      const uint32_t data = U32(c + g_off.materials.offset), n = U32(c + g_off.materials.offset + 4);
      for (uint32_t i = 0; Readable(data) && i < n && i < 64; ++i) {
        if (i) s += ',';
        Str(s, MaterialPath(U32(data + 4 * i), true));  // as the live feed passes it
      }
    } else if (p.kind == Kind::kDecal && g_off.decal_material.ok()) {
      Str(s, Path(U32(c + g_off.decal_material.offset)));
    }
    s += "]";
    if (g_off.bounds.ok()) {  // FBoxSphereBounds {Origin, BoxExtent, SphereRadius}
      const uint32_t b = c + g_off.bounds.offset;
      s += ",\"bounds\":{\"origin\":";
      Floats(s, b, 3);
      s += ",\"extent\":";
      Floats(s, b + 12, 3);
      fmt::format_to(std::back_inserter(s), ",\"radius\":{:.6g}}}", F32(b + 24));
    }
    bool hidden = g_off.hidden_game.ok() && (U32(c + g_off.hidden_game.offset) & g_off.hidden_game.mask);
    if (Readable(owner)) {
      if (!g_off.actor) {
        g_off.actor = true;
        g_off.actor_hidden = FindProp(U32(owner + 0x34), "bHidden");
      }
      if (g_off.actor_hidden.ok()) hidden |= (U32(owner + g_off.actor_hidden.offset) & g_off.actor_hidden.mask) != 0;
    }
    const float lrt = g_off.last_render_time.ok() ? F32(c + g_off.last_render_time.offset) : -1;
    fmt::format_to(std::back_inserter(s), ",\"hidden\":{},\"last_render_time\":{:.4f},\"rendered\":{}", hidden, lrt,
                   lrt >= now - 0.05f);
    if (p.kind == Kind::kParticle) Emitters(s, c);
    if (p.kind == Kind::kStatic && g_off.forced_lod.ok())
      fmt::format_to(std::back_inserter(s), ",\"lod\":{}", int32_t(U32(c + g_off.forced_lod.offset)));
    if (p.kind == Kind::kSkeletal) {
      if (g_off.predicted_lod.ok())
        fmt::format_to(std::back_inserter(s), ",\"lod\":{}", int32_t(U32(c + g_off.predicted_lod.offset)));
      if (g_off.space_bases.ok()) {
        const uint32_t data = U32(c + g_off.space_bases.offset), n = U32(c + g_off.space_bases.offset + 4);
        s += ",\"bones\":[";
        for (uint32_t i = 0; Readable(data) && i < n && i < 1024; ++i) {
          if (i) s += ',';
          Floats(s, data + 64 * i, 16);
        }
        s += "]";
      }
      if (Readable(mesh)) skeletons[mesh] = true;
    }
    s += "}";
  }
  s += "\n],\"skeletons\":{";
  first = true;
  for (const auto& [mesh, _] : skeletons) {
    if (!g_off.skel_asset) {
      g_off.skel_asset = true;
      g_off.ref_skeleton = FindProp(U32(mesh + 0x34), "RefSkeleton");
      g_off.skel_materials = FindProp(U32(mesh + 0x34), "Materials");
      REXLOG_INFO("scenefeed: SkeletalMesh RefSkeleton +{:X} Materials +{:X}", g_off.ref_skeleton.offset,
                  g_off.skel_materials.offset);
    }
    if (!first) s += ",\n";
    first = false;
    Str(s, Path(mesh));
    s += ':';
    const size_t before = s.size();
    Skeleton(s, mesh);
    if (s.size() == before) s += "null";
  }
  s += "}";
  LightsPostJson(s, world_info);
  s += "}\n";
  return s;
}

struct State {
  int dump_left = 0, dump_every = 1, time_left = 0, emitters_left = 0;
  bool cached = false;
  uint32_t frame = 0, written = 0;
  float last_real_time = -1;
  std::vector<Primitive> prims;
  uint32_t prims_age = 1u << 30;
  std::vector<Times> times;
  std::string dir = [] {
    const char* v = std::getenv("BOTS_SCENEFEED_DIR");
    return std::string(v && *v ? v : "scenefeed");
  }();
};
State g_state;

double Ms(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

void ReportTimes() {
  auto& v = g_state.times;
  if (v.empty()) return;
  auto stat = [&](double Times::*m, const char* name) {
    std::vector<double> x;
    for (auto& t : v) x.push_back(t.*m);
    std::sort(x.begin(), x.end());
    REXLOG_INFO("scenefeed time: {:<9} median {:.3f} ms  p90 {:.3f}  max {:.3f}  ({} frames)", name, x[x.size() / 2],
                x[x.size() * 9 / 10], x.back(), x.size());
  };
  stat(&Times::enumerate, "enumerate");
  stat(&Times::extract, "extract");
  stat(&Times::json, "json");
  stat(&Times::write, "write");
  REXLOG_INFO("scenefeed time: {} primitives of {} objects (last frame)", v.back().primitives, v.back().objects);
  v.clear();
}

void Census() {
  if (!FindObjectTable()) {
    REXLOG_WARN("scenefeed census: object table not found");
    return;
  }
  struct Count {
    uint32_t instances = 0, attached = 0, hidden = 0, rendered = 0;
    Kind kind;
  };
  std::unordered_map<std::string, Count> by_class;
  uint32_t world_info = 0;
  Camera cam;
  ReadCamera(cam, world_info);
  static Field time_seconds;
  if (Readable(world_info) && !time_seconds.ok()) time_seconds = FindProp(U32(world_info + 0x34), "TimeSeconds");
  const float now = time_seconds.ok() ? F32(world_info + time_seconds.offset) : 0;
  const uint32_t data = U32(g_objects), count = U32(g_objects + 4);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t o = U32(data + 4 * i);
    if (!o) continue;
    const ClassInfo& ci = Classify(U32(o + 0x34));
    if (ci.kind == Kind::kNone) continue;
    Count& c = by_class[ci.name];
    c.kind = ci.kind;
    ++c.instances;
    if (!U32(o + g_off.scene_info.offset)) continue;
    ++c.attached;
    if (U32(o + g_off.hidden_game.offset) & g_off.hidden_game.mask) ++c.hidden;
    if (F32(o + g_off.last_render_time.offset) >= now - 0.05f) ++c.rendered;
  }
  REXLOG_INFO("scenefeed census: {} objects, time {:.3f}", count, now);
  for (const auto& [name, c] : by_class)
    REXLOG_INFO("scenefeed census: {:<34} {:<9} instances {:>6} attached {:>6} hidden {:>5} rendered {:>5}", name,
                KindName(c.kind), c.instances, c.attached, c.hidden, c.rendered);
}

// Is <p> a live UObject (its Index points back at it in the object table)?
bool IsObject(uint32_t p) {
  if (!Readable(p) || !g_objects) return false;
  const uint32_t index = U32(p + 0x04);
  return index < U32(g_objects + 4) && U32(U32(g_objects) + 4 * index) == p;
}
// A live UClass: an object whose class is the class object UClass, the one object that is its own class. (A freed
// component's +0x34 can hold any pointer, including a live object that is not a class; walking its "superclass" chain
// read garbage and crashed a T480 run.)
bool NotAClass(uint32_t cls) {
  if (!g_objects) return !Readable(cls);
  if (!IsObject(cls)) return true;
  const uint32_t meta = U32(cls + 0x34);
  return !IsObject(meta) || U32(meta + 0x34) != meta;
}

// <o> is still the live object at object-table position <index>. Unlike IsObject this reads only the table, never
// <o>'s own memory: a component kept from an earlier frame may have been freed by a level unload into memory that is
// no longer mapped, and reading it there faults (chapter loads crashed in Track's per-frame checks).
bool AliveAt(uint32_t o, uint32_t index) {
  return g_objects && index < U32(g_objects + 4) && U32(U32(g_objects) + 4 * index) == o;
}

// Research dump for the native particle structures: every attached ParticleSystemComponent's EmitterInstances,
// raw (guest memory, big-endian), plus whatever their first 0x200 bytes point at. emitters_<frame>.bin holds
// regions {u32 address, u32 length, bytes}; emitters_<frame>.json indexes components and names the UObjects those
// pointers hit.
void DumpEmitters(uint32_t frame, const std::vector<Primitive>& prims) {
  static Field instances;
  std::string json = fmt::format("{{\"frame\":{},\"components\":[\n", frame);
  std::string bin;
  std::unordered_map<uint32_t, bool> done;
  auto region = [&](uint32_t a, uint32_t len) {
    if (!Readable(a) || done.count(a)) return;
    done[a] = true;
    const uint32_t h[2] = {a, len};
    bin.append(reinterpret_cast<const char*>(h), 8);
    bin.append(reinterpret_cast<const char*>(Raw(a)), len);
  };
  std::unordered_map<uint32_t, std::string> objects;
  bool first = true;
  for (const Primitive& p : prims) {
    if (p.kind != Kind::kParticle) continue;
    const uint32_t c = p.component;
    if (!instances.ok()) instances = FindProp(U32(c + 0x34), "EmitterInstances");
    if (!instances.ok()) return;
    const uint32_t data = U32(c + instances.offset), n = U32(c + instances.offset + 4);
    if (!first) json += ",\n";
    first = false;
    json += fmt::format("{{\"component\":{},\"template\":", c);
    Str(json, Path(g_off.template_ref.ok() ? U32(c + g_off.template_ref.offset) : 0));
    json += ",\"name\":";
    Str(json, Path(c));
    json += ",\"transform\":";
    Floats(json, c + g_off.local_to_world.offset, 16);
    json += ",\"instances\":[";
    for (uint32_t i = 0; Readable(data) && i < n && i < 64; ++i) {
      const uint32_t inst = U32(data + 4 * i);
      json += fmt::format("{}{}", i ? "," : "", inst);
      if (!Readable(inst)) continue;
      region(inst, 0x400);
      for (uint32_t k = 0; k < 0x200; k += 4) {
        const uint32_t q = U32(inst + k);
        if (!Readable(q) || q == inst) continue;
        if (IsObject(q)) {
          objects[q] = Path(q) + " (" + ClassName(q) + ")";
          continue;
        }
        region(q, 0x2000);
      }
    }
    json += "]}";
  }
  json += "\n],\"objects\":{";
  first = true;
  for (const auto& [a, name] : objects) {
    json += fmt::format("{}\"{}\":", first ? "" : ",", a);
    first = false;
    Str(json, name);
  }
  json += "}}\n";
  char stem[64];
  std::snprintf(stem, sizeof(stem), "/emitters_%06u", frame);
  std::ofstream(g_state.dir + stem + ".json", std::ios::binary) << json;
  std::ofstream(g_state.dir + stem + ".bin", std::ios::binary) << bin;
}

void RequestDraws(int frames) {
  std::error_code ec;
  std::filesystem::create_directories(g_state.dir, ec);
  std::ofstream(g_state.dir + "/draws.req") << frames << "\n";
  REXLOG_INFO("scenefeed: asked the renderer for {} frames of draws ({}/draws.req)", frames, g_state.dir);
}
}  // namespace

bool Command(uint8_t* base, const std::string& cmd) {
  if (cmd.rfind("scenefeed", 0) != 0) return false;
  g_base = base;
  char what[32] = {}, extra[32] = {};
  int n = 0, every = 1;
  std::sscanf(cmd.c_str(), "scenefeed %31s %d %31s", what, &n, extra);
  const std::string w = what;
  if (w == "dump") {
    if (std::isdigit(uint8_t(extra[0]))) every = std::max(1, std::atoi(extra));
    g_state.dump_left = std::max(1, n), g_state.dump_every = every;
    std::error_code ec;
    std::filesystem::create_directories(g_state.dir, ec);
    REXLOG_INFO("scenefeed: dumping {} frames (every {}) to {}", g_state.dump_left, every, g_state.dir);
  } else if (w == "time") {
    g_state.time_left = std::max(1, n), g_state.cached = std::string_view(extra) == "cached";
  } else if (w == "census") {
    Census();
  } else if (w == "emitters") {
    g_state.emitters_left = std::max(1, n);
    std::error_code ec;
    std::filesystem::create_directories(g_state.dir, ec);
  } else if (w == "draws") {
    RequestDraws(std::max(1, n));
  } else {
    REXLOG_WARN("scenefeed: unknown command '{}'", cmd);
  }
  return true;
}

void Tick(uint8_t* base) {
  State& st = g_state;
  if (!st.dump_left && !st.time_left && !st.emitters_left) return;
  g_base = base;
  // Once per game frame: the input poll runs more than once a frame, so only a new RealTimeSeconds counts.
  Camera cam;
  uint32_t world_info = 0;
  const auto t0 = std::chrono::steady_clock::now();
  ReadCamera(cam, world_info);
  static Field real_time;
  if (Readable(world_info) && !real_time.ok()) real_time = FindProp(U32(world_info + 0x34), "RealTimeSeconds");
  if (!real_time.ok() || !Readable(world_info)) return;
  const float rt = F32(world_info + real_time.offset);
  if (rt == st.last_real_time) return;
  st.last_real_time = rt;
  ++st.frame;

  Times t;
  const bool dumping = st.dump_left > 0;
  const bool full = dumping || !st.cached || ++st.prims_age >= 64;
  if (full) {
    Enumerate(st.prims, t);
    st.prims_age = 0;
  } else {
    // Incremental-tracking stand-in: drop entries that were detached or reused since the last full walk.
    std::erase_if(st.prims, [](const Primitive& p) {
      return !Readable(p.component) || Classify(U32(p.component + 0x34)).kind != p.kind ||
             !U32(p.component + g_off.scene_info.offset);
    });
  }
  const auto t1 = std::chrono::steady_clock::now();
  t.enumerate = Ms(t0, t1);
  t.primitives = uint32_t(st.prims.size());
  if (!t.objects && g_objects) t.objects = U32(g_objects + 4);
  const int64_t host_us =
      std::chrono::duration_cast<std::chrono::microseconds>(t0.time_since_epoch()).count();

  if (st.emitters_left > 0) {
    if (!full) Enumerate(st.prims, t);
    DumpEmitters(st.frame, st.prims);
    if (!--st.emitters_left) REXLOG_INFO("scenefeed: emitter dump finished (frame {})", st.frame);
    if (!dumping && !st.time_left) return;
  }
  if (dumping) {
    if ((st.frame % st.dump_every) == 0) {
      const auto j0 = std::chrono::steady_clock::now();
      const std::string json = FrameJson(st.frame, cam, world_info, st.prims, host_us);
      const auto j1 = std::chrono::steady_clock::now();
      char name[64];
      std::snprintf(name, sizeof(name), "/frame_%06u.json", st.frame);
      std::ofstream(st.dir + name, std::ios::binary) << json;
      const auto j2 = std::chrono::steady_clock::now();
      t.json = Ms(j0, j1), t.write = Ms(j1, j2);
      ++st.written;
      --st.dump_left;
      st.times.push_back(t);
      if (!st.dump_left) {
        REXLOG_INFO("scenefeed: wrote {} frames to {} (last: {} primitives)", st.written, st.dir, t.primitives);
        ReportTimes();
      }
    }
    return;
  }
  // Timing only: read every field the JSON would carry, without formatting.
  const auto e0 = std::chrono::steady_clock::now();
  volatile float sink = 0;
  for (const Primitive& p : st.prims) {
    const uint32_t c = p.component;
    for (int i = 0; i < 16; ++i) sink = sink + F32(c + g_off.local_to_world.offset + 4 * i);
    for (int i = 0; i < 7; ++i) sink = sink + F32(c + g_off.bounds.offset + 4 * i);
    sink = sink + float(U32(c + g_off.hidden_game.offset) & 1) + F32(c + g_off.last_render_time.offset);
    if (g_off.owner.ok()) sink = sink + float(U32(c + g_off.owner.offset) & 1);
    if (p.kind == Kind::kSkeletal && g_off.space_bases.ok()) {
      const uint32_t data = U32(c + g_off.space_bases.offset), n = U32(c + g_off.space_bases.offset + 4);
      for (uint32_t i = 0; Readable(data) && i < n && i < 1024; ++i)
        for (int k = 0; k < 16; ++k) sink = sink + F32(data + 64 * i + 4 * k);
    }
  }
  t.extract = Ms(e0, std::chrono::steady_clock::now());
  st.times.push_back(t);
  if (!--st.time_left) {
    REXLOG_INFO("scenefeed time ({}):", st.cached ? "cached list, full walk every 64 frames" : "full walk every frame");
    ReportTimes();
  }
}


// Hybrid fill 4: publish this frame's static and skeletal meshes to the n1 renderer (hybrid_state.h HybridScene). A cached
// primitive list, re-walked every BOTS_N1_RESCAN frames (default 16; the walk costs about 1.5 ms), each entry checked
// every frame as the timing mode does. Paths are interned per component and rebuilt when its mesh or materials change.
namespace {
struct LiveComponent {
  uint32_t name = 0, outer = 0, mesh = 0, mats = 0, mat_count = 0;
  const char* mesh_path = nullptr;
  const char* light_path = nullptr;
  uint32_t dle = 0;
  const char* env_path = nullptr;
  bool runtime = false;  // a material was made at run time (MaterialPath): re-read its parameters every frame
  std::vector<const char*> materials;
  std::vector<uint8_t> capped;  // per material: a variant past InternMaterial's cap (material_slots.h)
  std::vector<uint64_t> fingerprints;  // per material, when `runtime` (MaterialFingerprint)
  std::vector<struct MicWatch*> mics;  // the cooked material instances this component draws with
};
// What an emitter's LOD level says about how to draw it, cached per LOD level (the property reads walk class records).
struct LiveEmitter {
  uint32_t name = 0, outer = 0, material = 0, type_data = 0;
  int kind = -1;  // 0 sprite, 1 mesh, 2 beam (B-263: drawn as a velocity-aligned sprite), -1 not drawn (trail, other)
  uint32_t align = 0, sub_h = 1, sub_v = 1, sub_method = 0, local_space = 0;
  uint32_t lock_axis = 0;  // EParticleAxisLock (LockAxisFlags of the LOD level's OrientationAxisLock module)
  uint32_t max_draw = UINT32_MAX;  // B-242: RequiredModule MaxDrawCount when bUseMaxDrawCount, else no cap
  const char* material_path = nullptr;
  const char* mesh_path = nullptr;
};
// A SpeedTreeComponent: the paths the renderer needs, cached until the component's tree changes.
struct LiveTree {
  uint32_t tree = 0;
  const char* component_path = nullptr;
  const char* asset_path = nullptr;
};
// B-228: a DecalComponent the feed knows of (attached or not), and its material path, rebuilt when the material or
// its parameters change (MaterialFingerprint).
struct LiveDecal {
  uint32_t component = 0, index = 0;
  uint32_t mat = 0;
  uint64_t fp = 0;
  bool runtime = false;  // the material was made at run time (MaterialPath): re-read its parameters every frame
  const char* material = nullptr;
};
using LightVolume = std::vector<std::array<float, 4>>;

struct LiveState {
  std::vector<Primitive> prims;
  // B-228 decals (BOTS_N1_DECALS=0: none). Tracked like lights (the walks; no hook adds them), sent while attached.
  std::vector<LiveDecal> decals;
  bool decals_on = [] {
    const char* v = std::getenv("BOTS_N1_DECALS");
    return !(v && v[0] == '0');
  }();
  // B-234: this frame's component -> its index in `instances`, kept as a flat table by the component's UObject index
  // (no per-frame hash inserts). A slot is current when its component matches and its stamp is this walk's frame.
  struct InstSlot {
    uint32_t component = 0, index = 0;
    uint64_t frame = 0;
  };
  std::vector<InstSlot> inst_slots;
  std::unordered_map<uint32_t, uint32_t> inst_of;  // BOTS_FEED_LEGACY=1: the pre-B-234 map
  bool legacy = [] {
    const char* v = std::getenv("BOTS_FEED_LEGACY");
    return v && *v && *v != '0';
  }();
  std::vector<Primitive> particle_prims;
  std::vector<Primitive> tree_prims;
  std::unordered_map<uint32_t, LiveTree> trees;
  bool trees_on = [] {
    const char* v = std::getenv("BOTS_N1_TREES");
    return !(v && !std::strncmp(v, "off", 3));
  }();
  std::unordered_map<uint32_t, LiveEmitter> emitters;
  // B-263: Beam2 emitters (minigun/assault rifle muzzle flames) as camera-facing strips from their source to their
  // target (BOTS_N1_BEAMS=0: not drawn, as before).
  bool beams_on = [] {
    const char* v = std::getenv("BOTS_N1_BEAMS");
    return !(v && v[0] == '0');
  }();
  bool particles = [] {
    const char* v = std::getenv("BOTS_N1_PARTICLES");
    return !(v && (v[0] == '0'));
  }();
  uint32_t age = 1u << 30, rescan = [] {
    const char* v = std::getenv("BOTS_N1_RESCAN");
    uint32_t every = uint32_t(v && *v ? std::max(1, std::atoi(v)) : 16);
    // Particle components come and go within a few frames (muzzle flashes): look for them more often.
    const char* pv = std::getenv("BOTS_N1_PRESCAN");
    const char* on = std::getenv("BOTS_N1_PARTICLES");
    if (on && on[0] == '0') return every;
    return std::min(every, uint32_t(pv && *pv ? std::max(1, std::atoi(pv)) : 4));
  }();
  float last_real_time = -1;
  uint64_t frame = 0;
  uint32_t lighting_builds = 0, env_stamp = 0;
  bool json_feed = [] {
    const char* v = std::getenv("BOTS_N1_FEED");
    return v && !std::strcmp(v, "json");
  }();
  bool verify_feed = [] {
    const char* v = std::getenv("BOTS_N1_FEED_VERIFY");
    return v && v[0] == '1';
  }();
  std::vector<LightVolume> sun_inclusions, sun_exclusions;
  std::array<uint32_t, 4> sun_guid{};
  HybridLighting next_light, last_light;  // the build in progress; the last state the renderer was given
  HybridFog last_fog = {};
  HybridPost last_post = {};
  std::vector<const char*> last_materials;
  std::vector<HybridPostParam> last_params;
  std::vector<float> last_fogvols;
  std::vector<uint32_t> fog_volume_prims;
  uint64_t post_quick = 0;  // B-266: PostQuick() after the last post read
  bool have_fog_post = false;
  uint32_t feed_every = [] {
    const char* v = std::getenv("BOTS_N1_FEED_EVERY");
    return uint32_t(v && *v ? std::max(0, std::atoi(v)) : 2);
  }();
  std::unordered_map<uint32_t, LiveComponent> components;
  std::unordered_map<std::string, std::unique_ptr<char[]>> strings;
  HybridScene building;
  // Tracking (BOTS_N1_TRACK, default on): the lists come from the FScene::Add* hooks plus a slow sliced walk, not from
  // a whole-table walk every few frames. `known` holds every component on one of the lists.
  bool track = [] {
    const char* v = std::getenv("BOTS_N1_TRACK");
    return !(v && v[0] == '0');
  }();
  uint32_t slice = [] {  // the sliced walk covers the table in this many frames
    const char* v = std::getenv("BOTS_N1_TRACK_SLICES");
    return uint32_t(v && *v ? std::max(1, std::atoi(v)) : 64);
  }();
  bool tracking = false;  // the first full walk has run
  uint32_t walk_pos = 0;
  std::unordered_map<uint32_t, uint32_t> known;  // tracked component -> its object-table position
  std::vector<uint32_t> lights, fog;
  // Components a hook reported that were not attached yet (the game can add a component to a scene before it sets
  // the state TrackAdd checks): retried every frame until they are attached, gone, or kPendingFrames old.
  struct Pending {
    uint32_t frames, index;
  };
  std::unordered_map<uint32_t, Pending> pending;  // component -> frames left, its object-table position
  // Frames left of full walks after a burst of adds (a level made visible; see Track).
  uint32_t burst_walks = 0;
};
LiveState g_live;

// Components the game added to a scene (FScene::AddPrimitive / AddLight / AddHeightFog / AddFogVolume, hooked below)
// since the feed last looked. Filled on the game thread; the mutex only guards against an add from another thread.
std::mutex g_added_mutex;
struct AddedComponent {
  uint32_t component, index;  // index: its object-table position, read by the hook while it is live
};
std::vector<AddedComponent> g_added;

const char* Intern(const std::string& v) {
  if (v.empty()) return nullptr;
  auto it = g_live.strings.find(v);
  if (it == g_live.strings.end()) {
    auto copy = std::make_unique<char[]>(v.size() + 1);
    std::memcpy(copy.get(), v.c_str(), v.size() + 1);
    it = g_live.strings.emplace(v, std::move(copy)).first;
  }
  return it->second.get();
}

// Intern a material name. Run-time instances carry their parameters ("<path>?..."), and some change them per use
// (tracer smoke: a start time and length per shot), so each variant is a new name. n1 gives a variant's GPU material
// back once nothing names it for a few seconds, but the names themselves stay (here, in the host's handle table and in
// n1's resolver), so a runaway guard remains: past kVariantsPerBase for one cooked material, or kVariantsTotal in all,
// new ones get nullptr and the primitive is not drawn. (Falling back to the cooked material's own values drew
// BulletTracerSmoke_MAT with no fade and no length: long opaque white streams across the screen. The old cap of 64
// per material was reached after about a minute of a firefight.) A variant name is under 300 bytes, so the guard
// bounds this at a few tens of MB; 16384 tracers is hours of shooting.
const char* InternMaterial(const std::string& v) {
  constexpr size_t kVariantsPerBase = 16384, kVariantsTotal = 65536;
  static std::unordered_map<std::string, size_t> per_base;
  static size_t total = 0;
  const size_t q = v.find('?');
  if (q == std::string::npos || g_live.strings.count(v)) return Intern(v);
  size_t& n = per_base[v.substr(0, q)];
  if (n >= kVariantsPerBase || total >= kVariantsTotal) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXLOG_INFO("scenefeed: material variant cap reached ({}); further variants are not drawn", v);
    }
    return nullptr;
  }
  ++n, ++total;
  return Intern(v);
}

// Material instances the game makes at run time: in the Transient package (weapon pickups, tinted characters) or
// under a level's actors ("<Map>.TheWorld.PersistentLevel.<Actor>.MaterialInstanceConstant_N": tracer smoke,
// vehicle paint). No cooked file holds them.
bool RuntimeObject(const std::string& path) {
  return path.starts_with("Transient.") || path.find(".TheWorld.") != std::string::npos;
}

// One parameter array of a MaterialInstanceConstant (ScalarParameterValues, VectorParameterValues,
// TextureParameterValues), appended as "&<kind>:<name>=<value>" unless an outer instance already set that name.
void InstanceParams(std::string& out, std::vector<uint32_t>& seen, uint32_t mic, const char* array, char kind) {
  const uint32_t rec = PropRecord(mic, array);
  if (!rec) return;
  const uint32_t inner = U32(rec + 0x84);  // UArrayProperty Inner: a StructProperty
  const uint32_t st = Readable(inner) ? U32(inner + 0x84) : 0;
  if (!Readable(st)) return;
  const uint32_t size = U32(inner + 0x48);
  const Field name = FindProp(st, "ParameterName"), value = FindProp(st, "ParameterValue");
  if (!name.ok() || !value.ok() || !size || size > 0x200) return;
  const uint32_t at = mic + U32(rec + 0x64), data = U32(at), n = U32(at + 4);
  for (uint32_t k = 0; Readable(data) && k < n && k < 32; ++k) {
    const uint32_t e = data + k * size, nm = U32(e + name.offset);
    const uint32_t key = (uint32_t(kind) << 24) ^ nm;
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
    seen.push_back(key);
    fmt::format_to(std::back_inserter(out), "&{}:{}=", kind, NameText(nm));
    if (kind == 's') {
      fmt::format_to(std::back_inserter(out), "{:.4g}", F32(e + value.offset));
    } else if (kind == 'v') {
      const uint32_t v = e + value.offset;
      fmt::format_to(std::back_inserter(out), "{:.4g},{:.4g},{:.4g},{:.4g}", F32(v), F32(v + 4), F32(v + 8), F32(v + 12));
    } else {
      const uint32_t t = U32(e + value.offset);
      if (IsObject(t)) out += Path(t);
    }
  }
}

// A material's path for the renderer: the first cooked material up the Parent chain. With `params`, a run-time
// instance's own parameter values follow after '?' ("<path>?&s:Name=v&v:Name=r,g,b,a&t:Name=<texture>"; n1's
// matir applies them over the cooked chain), so per-instance looks (paint, tint, fades) survive. `runtime` is set
// when the material was made at run time, as its parameters can change from frame to frame.
std::string MaterialPath(uint32_t m, bool params, bool* runtime) {
  std::string extra;
  std::vector<uint32_t> seen;
  for (int depth = 0; depth < 8 && IsObject(m); ++depth) {
    std::string p = Path(m);
    if (!RuntimeObject(p)) return extra.empty() ? p : p + "?" + extra;
    if (runtime) *runtime = true;
    if (params && !std::strcmp(ClassName(m), "MaterialInstanceConstant")) {
      InstanceParams(extra, seen, m, "ScalarParameterValues", 's');
      InstanceParams(extra, seen, m, "VectorParameterValues", 'v');
      InstanceParams(extra, seen, m, "TextureParameterValues", 't');
    }
    m = PropU32(m, "Parent");
  }
  return {};
}

// Everything MaterialPath(m, true) reads, hashed without building any strings: each object up the Parent chain (its
// address, name, outer and class) and, for a MaterialInstanceConstant, the raw bytes of its three parameter arrays
// (names, values and texture references). Equal fingerprints give the same MaterialPath, so a run-time instance's
// path is rebuilt only when one of these changed. The property records are looked up once per class. Texture
// parameters are hashed by address: a texture freed and another loaded at the same address while the instance
// keeps pointing at it would be missed (BOTS_N1_MIC_CHECK=1 counts any mismatch).
const bool g_fingerprint_bytes = [] {  // BOTS_FEED_LEGACY=1: the byte-at-a-time hash
  const char* v = std::getenv("BOTS_FEED_LEGACY");
  return v && *v && *v != '0';
}();
uint64_t MaterialFingerprint(uint32_t m) {
  struct Layout {
    bool mic = false;
    uint32_t offset[3] = {}, size[3] = {};  // size 0: the class has no such array
  };
  static std::unordered_map<uint32_t, Layout> layouts;
  uint64_t h = 1469598103934665603ull;
  auto mix = [&h](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
  for (int depth = 0; depth < 8 && IsObject(m); ++depth) {
    const uint32_t cls = U32(m + 0x34);
    mix(m), mix(U32(m + 0x2C)), mix(U32(m + 0x28)), mix(cls);
    auto [it, fresh] = layouts.try_emplace(cls);
    Layout& l = it->second;
    if (fresh && !std::strcmp(ClassName(m), "MaterialInstanceConstant")) {
      l.mic = true;
      const char* arrays[3] = {"ScalarParameterValues", "VectorParameterValues", "TextureParameterValues"};
      for (int k = 0; k < 3; ++k) {
        const uint32_t rec = PropRecord(m, arrays[k]);
        const uint32_t inner = rec ? U32(rec + 0x84) : 0;
        const uint32_t size = Readable(inner) ? U32(inner + 0x48) : 0;
        if (size && size <= 0x200) l.offset[k] = U32(rec + 0x64), l.size[k] = size;
      }
    }
    if (l.mic) {
      for (int k = 0; k < 3; ++k) {
        if (!l.size[k]) continue;
        const uint32_t at = m + l.offset[k], data = U32(at), n = std::min<uint32_t>(U32(at + 4), 32);
        mix(data), mix(n);
        if (!Readable(data)) continue;
        const uint8_t* bytes = Raw(data);
        const uint32_t end = n * l.size[k];
        uint32_t i = 0;
        if (!g_fingerprint_bytes) {  // B-234: eight bytes a step (equality only; the guest bytes stay big-endian)
          for (; i + 8 <= end; i += 8) {
            uint64_t w;
            std::memcpy(&w, bytes + i, 8);
            h = (h ^ w) * 1099511628211ull;
            h ^= h >> 29;
          }
        }
        for (; i < end; ++i) h = (h ^ bytes[i]) * 1099511628211ull;
      }
    }
    m = PropU32(m, "Parent");
  }
  return h;
}
}  // namespace

namespace {
// B-188: the lighting feed as binary records (hybrid_state.h HybridLighting), read from the same guest objects
// CompactLightJson / LightsPostJson walk, with the same per-field defaults the renderer applies to a missing JSON
// property. Property records are looked up once per class.
struct FieldEx {
  uint32_t offset = 0xFFFFFFFF, mask = 0, sub = 0;  // sub: the struct class of a struct property, the enum of a byte one
  bool ok() const { return offset != 0xFFFFFFFF; }
};

FieldEx FindEx(uint32_t cls, const char* name) {
  for (int depth = 0; Readable(cls) && depth < 16; cls = U32(cls + 0x3C), ++depth)
    for (uint32_t f = U32(cls + 0x50), n = 0; Readable(f) && n < 4096; f = U32(f + 0x40), ++n)
      if (!std::strcmp(NameText(U32(f + 0x2C)), name)) {
        FieldEx out{U32(f + 0x64), 0, U32(f + kBoolMask)};
        if (!std::strcmp(ClassName(f), "BoolProperty")) out.mask = out.sub;
        return out;
      }
  return {};
}

// A member of a struct property: the struct's class is the property's `sub`.
FieldEx Member(const FieldEx& prop, const char* name) { return prop.ok() ? FindEx(prop.sub, name) : FieldEx{}; }

float FieldF(uint32_t base, const FieldEx& f, float fallback) { return f.ok() ? F32(base + f.offset) : fallback; }
bool FieldB(uint32_t base, const FieldEx& f) { return f.ok() && (U32(base + f.offset) & f.mask); }

// A Color struct's R, G, B members (bytes).
struct ColorLayout {
  FieldEx r, g, b;
  void Init(const FieldEx& prop) { r = Member(prop, "R"), g = Member(prop, "G"), b = Member(prop, "B"); }
  void Bytes(uint32_t base, const FieldEx& prop, float out[3]) const {
    const uint32_t at = base + prop.offset;
    out[0] = r.ok() ? float(*Raw(at + r.offset)) : 0.f;
    out[1] = g.ok() ? float(*Raw(at + g.offset)) : 0.f;
    out[2] = b.ok() ? float(*Raw(at + b.offset)) : 0.f;
  }
};

constexpr uint32_t kLfEnabled = 1, kLfBaked = 2, kLfCast = 4, kLfStatic = 8, kLfDynamic = 16, kLfCastShadows = 32,
                   kLfModulated = 64, kLfSkyRaw = 128, kLfUseVolumes = 256, kLfSun = 512;

struct LightLayout {
  int kind = -1;  // HybridLight::kind, -1: not a class the renderer reads
  FieldEx l2w, brightness, color, affects, channels, direct, lower_b, lower_c, wsil, env, enabled, radius, falloff,
      inner, outer, cast, ch_static, ch_dynamic, ch_initialized, use_volumes, inclusions, exclusions, guid, force_dynamic;
  // B-205: the shadow light's fields (modulated shadows). `modulate`: LightShadowMode's value for
  // LightShadow_Modulate, -1 if the enum has none.
  FieldEx cast_shadows, shadow_mode, mod_color, mod_r, mod_g, mod_b, mod_fade, shadow_falloff, min_falloff;
  int modulate = -1;
  ColorLayout color_l, lower_l;
  FieldEx sh_r, sh_g, sh_b, sh_rv, sh_gv, sh_bv;
};

// bInitialized is masked out before testing whether a light and primitive component share a channel.
uint32_t LightingChannels(uint32_t component, const FieldEx& channels, const FieldEx& initialized) {
  return channels.ok() ? U32(component + channels.offset) & ~initialized.mask : ~0u;
}

const LightLayout& LayoutFor(uint32_t light) {
  static std::unordered_map<uint32_t, LightLayout> layouts;
  const uint32_t cls = U32(light + 0x34);
  auto [it, fresh] = layouts.try_emplace(cls);
  LightLayout& L = it->second;
  if (!fresh) return L;
  const std::string_view name = ClassName(light);
  L.kind = name == "PointLightComponent"                  ? 0
           : name == "SpotLightComponent"                 ? 1
           : name == "DirectionalLightComponent"          ? 2
           : name == "SphericalHarmonicLightComponent"    ? 3
           : name == "SkyLightComponent"                  ? 4
                                                          : -1;
  if (L.kind < 0) return L;
  L.l2w = FindEx(cls, "LightToWorld"), L.brightness = FindEx(cls, "Brightness"), L.color = FindEx(cls, "LightColor");
  L.affects = FindEx(cls, "LightAffectsClassification"), L.channels = FindEx(cls, "LightingChannels");
  L.guid = FindEx(cls, "LightGuid");
  L.force_dynamic = FindEx(cls, "bForceDynamicLight");
  L.direct = FindEx(cls, "UseDirectLightMap"), L.lower_b = FindEx(cls, "LowerBrightness");
  L.lower_c = FindEx(cls, "LowerColor"), L.wsil = FindEx(cls, "WorldSpaceIncidentLighting");
  L.env = FindEx(cls, "LightEnvironment"), L.enabled = FindEx(cls, "bEnabled"), L.radius = FindEx(cls, "Radius");
  L.falloff = FindEx(cls, "FalloffExponent"), L.inner = FindEx(cls, "InnerConeAngle");
  L.outer = FindEx(cls, "OuterConeAngle"), L.cast = FindEx(cls, "CastDynamicShadows");
  L.ch_static = Member(L.channels, "Static"), L.ch_dynamic = Member(L.channels, "Dynamic");
  L.ch_initialized = Member(L.channels, "bInitialized");
  L.use_volumes = FindEx(cls, "bUseVolumes");
  if (L.kind == 2) {
    L.inclusions = FindEx(cls, "InclusionConvexVolumes");
    L.exclusions = FindEx(cls, "ExclusionConvexVolumes");
  }
  L.cast_shadows = FindEx(cls, "CastShadows"), L.shadow_mode = FindEx(cls, "LightShadowMode");
  L.mod_color = FindEx(cls, "ModShadowColor"), L.mod_fade = FindEx(cls, "ModShadowFadeoutExponent");
  L.shadow_falloff = FindEx(cls, "ShadowFalloffExponent"), L.min_falloff = FindEx(cls, "MinShadowFalloffRadius");
  L.mod_r = Member(L.mod_color, "R"), L.mod_g = Member(L.mod_color, "G"), L.mod_b = Member(L.mod_color, "B");
  if (L.shadow_mode.ok() && IsObject(L.shadow_mode.sub)) {  // a byte property's `sub` is its enum
    const uint32_t names = U32(L.shadow_mode.sub + 0x44), count = U32(L.shadow_mode.sub + 0x48);
    for (uint32_t k = 0; Readable(names) && k < count && k < 256; ++k)
      if (!std::strcmp(NameText(U32(names + 8 * k)), "LightShadow_Modulate")) L.modulate = int(k);
  }
  L.color_l.Init(L.color), L.lower_l.Init(L.lower_c);
  L.sh_r = Member(L.wsil, "R"), L.sh_g = Member(L.wsil, "G"), L.sh_b = Member(L.wsil, "B");
  L.sh_rv = Member(L.sh_r, "V"), L.sh_gv = Member(L.sh_g, "V"), L.sh_bv = Member(L.sh_b, "V");
  return L;
}

// A DynamicLightEnvironmentComponent's path, cached per object (re-read when the slot's name or outer changes).
struct DleInfo {
  uint32_t name = 0, outer = 0;
  const char* path = nullptr;
  uint32_t stamp = 0, index = 0;
};
std::unordered_map<uint32_t, DleInfo> g_dle;

uint32_t EnvIndex(HybridLighting& out, uint32_t dle, uint32_t stamp) {
  DleInfo& d = g_dle[dle];
  if (!d.path || d.name != U32(dle + 0x2C) || d.outer != U32(dle + 0x28)) {
    d.name = U32(dle + 0x2C), d.outer = U32(dle + 0x28);
    d.path = Intern(Path(dle));
    d.stamp = 0;
  }
  if (d.stamp != stamp) {
    d.stamp = stamp;
    d.index = uint32_t(out.paths.size());
    out.paths.push_back(d.path);
  }
  return d.index;
}

// FConvexVolume has two 12-byte arrays, planes and SIMD permuted planes.
// We only need the ordinary planes for the UE3 bounds test.
void ReadLightVolumes(std::vector<LightVolume>& out, uint32_t light, const FieldEx& field) {
  const uint32_t at = light + field.offset;
  const uint32_t count = field.ok() ? U32(at + 4) : 0;
  const uint32_t data = count ? U32(at) : 0;
  out.resize(count <= 1024 && Readable(data) ? count : 0);
  for (size_t i = 0; i < out.size(); ++i) {
    const uint32_t hull = data + uint32_t(i) * 24;
    const uint32_t planes = U32(hull), n = U32(hull + 4);
    auto& volume = out[i];
    volume.resize(n <= 1024 && Readable(planes) ? n : 0);
    for (size_t j = 0; j < volume.size(); ++j)
      for (uint32_t k = 0; k < 4; ++k) volume[j][k] = F32(planes + uint32_t(j) * 16 + k * 4);
  }
  std::erase_if(out, [](const LightVolume& volume) { return volume.empty(); });
}

// As in FLightSceneInfoCompact::AffectsPrimitive, a box touching an exclusion hull loses the light.
// A light with no inclusion hulls reaches the rest of the level.
bool SunReachesBounds(const LiveState& st, uint32_t c) {
  if (!g_off.bounds.ok() || (st.sun_inclusions.empty() && st.sun_exclusions.empty())) return true;
  const uint32_t b = c + g_off.bounds.offset;
  const std::array<float, 3> center{F32(b), F32(b + 4), F32(b + 8)};
  const std::array<float, 3> extent{F32(b + 12), F32(b + 16), F32(b + 20)};
  const auto intersects = [&](const LightVolume& volume) {
    return std::ranges::none_of(volume, [&](const auto& p) {
      const float distance = p[0] * center[0] + p[1] * center[1] + p[2] * center[2] - p[3];
      const float radius = std::abs(p[0]) * extent[0] + std::abs(p[1]) * extent[1] + std::abs(p[2]) * extent[2];
      return distance > radius;
    });
  };
  return std::ranges::none_of(st.sun_exclusions, intersects) &&
         (st.sun_inclusions.empty() || std::ranges::any_of(st.sun_inclusions, intersects));
}

// UE3's static mesh light cache checks IrrelevantLights even when the component has no lightmap.
bool SunIsIrrelevant(const LiveState& st, uint32_t c) {
  if (!g_off.irrelevant_lights.ok() || st.sun_guid == std::array<uint32_t, 4>{}) return false;
  const uint32_t at = c + g_off.irrelevant_lights.offset;
  const uint32_t count = U32(at + 4), data = U32(at);
  if (!count || !Readable(data) || count > (0xA0000000u - data) / 16u) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t guid = data + i * 16u;
    if (U32(guid) == st.sun_guid[0] && U32(guid + 4) == st.sun_guid[1] &&
        U32(guid + 8) == st.sun_guid[2] && U32(guid + 12) == st.sun_guid[3]) {
      return true;
    }
  }
  return false;
}

// The renderer's cut of the feed's lights (see LightsPostJson): baked or disabled level point and spot lights are
// the lightmaps' business and left out.
void LightsBin(HybridLighting& out, LiveState& st) {
  const uint32_t stamp = ++st.env_stamp;
  uint32_t sun = 0;
  size_t sun_index = 0;
  float sun_luma = 0.0f;
  for (uint32_t l : g_extras.lights) {
    if (!IsObject(l)) continue;
    const LightLayout& L = LayoutFor(l);
    if (L.kind < 0) continue;
    const uint32_t dle = L.env.ok() ? U32(l + L.env.offset) : 0;
    const bool has_env = IsObject(dle);
    const bool baked = FieldB(l, L.direct) || (L.affects.ok() && *Raw(l + L.affects.offset) == 2);
    if (!has_env && (L.kind == 0 || L.kind == 1) && (!FieldB(l, L.enabled) || baked)) continue;
    HybridLight& h = out.lights.emplace_back();
    std::memset(&h, 0, sizeof(h));
    h.kind = uint32_t(L.kind);
    std::array<uint32_t, 4> guid{};
    if (L.guid.ok()) {
      for (size_t k = 0; k < guid.size(); ++k) guid[k] = U32(l + L.guid.offset + uint32_t(k * sizeof(uint32_t)));
    }
    out.light_guids.push_back(guid);
    out.light_channels.push_back(LightingChannels(l, L.channels, L.ch_initialized));
    h.flags = (FieldB(l, L.enabled) ? kLfEnabled : 0) | (baked ? kLfBaked : 0) | (FieldB(l, L.cast) ? kLfCast : 0) |
              (!L.channels.ok() || (L.ch_static.ok() && (U32(l + L.channels.offset + L.ch_static.offset) & L.ch_static.mask))
                   ? kLfStatic
                   : 0) |
              (!L.channels.ok() || (L.ch_dynamic.ok() && (U32(l + L.channels.offset + L.ch_dynamic.offset) & L.ch_dynamic.mask))
                   ? kLfDynamic
                   : 0);
    if (FieldB(l, L.cast_shadows)) h.flags |= kLfCastShadows;
    if (FieldB(l, L.use_volumes)) h.flags |= kLfUseVolumes;  // B-328
    if (L.modulate >= 0 && *Raw(l + L.shadow_mode.offset) == L.modulate) h.flags |= kLfModulated;
    for (int k = 0; k < 3; ++k) {
      const FieldEx& m = k == 0 ? L.mod_r : k == 1 ? L.mod_g : L.mod_b;
      h.mod_shadow[k] = L.mod_color.ok() && m.ok() ? F32(l + L.mod_color.offset + m.offset) : 1.f;
    }
    h.mod_fade_exp = FieldF(l, L.mod_fade, 3.f), h.shadow_falloff_exp = FieldF(l, L.shadow_falloff, 2.f);
    h.min_shadow_falloff_radius = FieldF(l, L.min_falloff, 0.f);
    h.env = has_env ? EnvIndex(out, dle, stamp) : kHybridNone;
    h.radius = FieldF(l, L.radius, 0.f), h.falloff = FieldF(l, L.falloff, 2.f);
    h.inner_deg = FieldF(l, L.inner, 0.f), h.outer_deg = FieldF(l, L.outer, 44.f);
    if (L.l2w.ok()) {
      const uint32_t m = l + L.l2w.offset;
      for (int k = 0; k < 3; ++k) h.pos[k] = F32(m + 4 * (12 + k)), h.axis[k] = F32(m + 4 * (8 + k));
    }
    const float brightness = FieldF(l, L.brightness, 1.f);
    float c[3] = {0, 0, 0};
    if (L.color.ok()) L.color_l.Bytes(l, L.color, c);
    for (int k = 0; k < 3; ++k) h.color[k] = (c[k] / 255.f) * brightness;
    if (L.kind == 2 && !has_env && (h.flags & (kLfEnabled | kLfCast)) == (kLfEnabled | kLfCast)) {
      const float luma = h.color[0] * 0.3f + h.color[1] * 0.59f + h.color[2] * 0.11f;
      if (!sun || luma >= sun_luma) {
        sun = l;
        sun_index = out.lights.size() - 1;
        sun_luma = luma;
      }
    }
    const float lower_b = FieldF(l, L.lower_b, 0.f);
    float lc[3] = {0, 0, 0};
    if (L.lower_c.ok()) L.lower_l.Bytes(l, L.lower_c, lc);
    for (int k = 0; k < 3; ++k) h.lower[k] = (lc[k] / 255.f) * lower_b;
    // B-230: point and spot lights have no lower colour; they carry the raw LightColor / 255 there, so the renderer
    // can use UE3's sRGB-decoded light colour, pow(LightColor / 255, 2.2) * Brightness (the port's light pass).
    // B-245: directional and SH lights too (a light environment's directional pass gets the decoded colour as well).
    if (L.kind >= 0 && L.kind <= 3)
      for (int k = 0; k < 3; ++k) h.lower[k] = c[k] / 255.f;
    // B-249: a sky light has no use for its position or direction; it carries the raw LightColor / 255 and LowerColor / 255
    // there instead, so the renderer can decode both as UE3 does (pow(c / 255, 2.2) * brightness, the port's sky pass).
    if (L.kind == 4) {
      for (int k = 0; k < 3; ++k) h.pos[k] = c[k] / 255.f, h.axis[k] = lc[k] / 255.f;
      h.flags |= kLfSkyRaw;
    }
    h.sh = -1;
    if (L.wsil.ok() && L.sh_rv.ok() && L.sh_gv.ok() && L.sh_bv.ok()) {
      const uint32_t w = l + L.wsil.offset;
      h.sh = int32_t(out.sh.size() / 27);
      for (const auto& [m, v] : {std::pair{&L.sh_r, &L.sh_rv}, {&L.sh_g, &L.sh_gv}, {&L.sh_b, &L.sh_bv}})
        for (int k = 0; k < 9; ++k) out.sh.push_back(F32(w + m->offset + v->offset + 4 * k));
    }
  }
  // Mark the same light whose volumes we use below.
  // Older feeds still pick the brightest directional on the Rust side.
  st.sun_guid = {};
  if (sun) {
    out.lights[sun_index].flags |= kLfSun;
    if (!FieldB(sun, LayoutFor(sun).force_dynamic)) st.sun_guid = out.light_guids[sun_index];
  }
  if (sun && (out.lights[sun_index].flags & kLfUseVolumes)) {
    const LightLayout& layout = LayoutFor(sun);
    ReadLightVolumes(st.sun_inclusions, sun, layout.inclusions);
    ReadLightVolumes(st.sun_exclusions, sun, layout.exclusions);
  } else {
    st.sun_inclusions.clear();
    st.sun_exclusions.clear();
  }
}

// B-310: the primitive components owned by <actor> (outer == actor), as a debug dump: class, path, bounds, transform.
void LogActorPrimitives(uint32_t actor) {
  REXLOG_INFO("scenefeed fogvol actor {:08X} {} object {} table {} bounds {} l2w {}", actor, Path(actor), IsObject(actor),
              FindObjectTable(), g_off.bounds.ok(), g_off.local_to_world.ok());
  if (!IsObject(actor) || !FindObjectTable() || !g_off.bounds.ok() || !g_off.local_to_world.ok()) return;
  const uint32_t data = U32(g_objects), count = U32(g_objects + 4);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t o = U32(data + 4 * i);
    if (!o || U32(o + 0x28) != actor) continue;
    const uint32_t cls = U32(o + 0x34);
    if (Classify(cls).kind == Kind::kNone) continue;
    const uint32_t b = o + g_off.bounds.offset;
    const uint32_t m = o + g_off.local_to_world.offset;
    std::string mesh;
    if (g_off.static_mesh_ref.ok()) mesh = Path(U32(o + g_off.static_mesh_ref.offset));
    REXLOG_INFO("scenefeed fogvol prim {} {}: mesh {} bounds origin ({:.1f} {:.1f} {:.1f}) extent ({:.1f} {:.1f} {:.1f}) r {:.1f} "
                "l2w rows [{:.3f} {:.3f} {:.3f}] [{:.3f} {:.3f} {:.3f}] [{:.3f} {:.3f} {:.3f}] t ({:.1f} {:.1f} {:.1f})",
                ClassName(o), Path(o), mesh, F32(b), F32(b + 4), F32(b + 8), F32(b + 12), F32(b + 16), F32(b + 20), F32(b + 24),
                F32(m), F32(m + 4), F32(m + 8), F32(m + 16), F32(m + 20), F32(m + 24), F32(m + 32), F32(m + 36), F32(m + 40),
                F32(m + 48), F32(m + 52), F32(m + 56));
  }
}

void FogBin(HybridFog& fog) {
  std::memset(&fog, 0, sizeof(fog));
  for (uint32_t f : g_extras.fog) {
    if (!IsObject(f) || std::strcmp(ClassName(f), "HeightFogComponent")) continue;
    const uint32_t cls = U32(f + 0x34);
    static std::unordered_map<uint32_t, std::array<FieldEx, 7>> layouts;
    auto [it, fresh] = layouts.try_emplace(cls);
    auto& L = it->second;
    if (fresh) {
      const char* names[7] = {"bEnabled", "LightColor", "LightBrightness", "Density", "Height", "StartDistance",
                              "ExtinctionDistance"};
      for (int i = 0; i < 7; ++i) L[i] = FindEx(cls, names[i]);
    }
    if (!FieldB(f, L[0])) return;  // the first height fog decides, enabled or not
    fog.present = 1;
    float c[3] = {0, 0, 0};
    if (L[1].ok()) {
      ColorLayout cl;
      cl.Init(L[1]);
      cl.Bytes(f, L[1], c);
    }
    const float k = FieldF(f, L[2], 1.f);
    for (int i = 0; i < 3; ++i) fog.color[i] = (c[i] / 255.f) * k, fog.light_color[i] = c[i] / 255.f;
    fog.density = FieldF(f, L[3], 0.f), fog.height = FieldF(f, L[4], 0.f), fog.start = FieldF(f, L[5], 0.f);
    fog.extinction = FieldF(f, L[6], 1e8f);
    return;
  }
}

// Three numbers of a Color (bytes), Vector or LinearColor struct property, as the JSON writes them.
void Triple(uint32_t base, const FieldEx& prop, float out[3]) {
  out[0] = out[1] = out[2] = std::nanf("");
  if (!prop.ok()) return;
  const std::string_view type = NameText(U32(prop.sub + 0x2C));
  const uint32_t at = base + prop.offset;
  if (type == "Color") {
    const char* m[3] = {"R", "G", "B"};
    for (int i = 0; i < 3; ++i)
      if (const FieldEx f = FindEx(prop.sub, m[i]); f.ok()) out[i] = float(*Raw(at + f.offset));
  } else {
    const bool vec = type == "Vector";
    const char* m[3] = {vec ? "X" : "R", vec ? "Y" : "G", vec ? "Z" : "B"};
    for (int i = 0; i < 3; ++i)
      if (const FieldEx f = FindEx(prop.sub, m[i]); f.ok()) out[i] = F32(at + f.offset);
  }
}

// B-310: the primitives bounding fog volume <f>: the static meshes owned by the actors in its FogVolumeActors list. The
// owner scan walks every object, so a result is kept per component (an empty one is retried a few times: the actors
// may stream in after the volume).
std::vector<uint32_t> FogVolumePrims(uint32_t f) {
  static std::unordered_map<uint32_t, std::pair<std::vector<uint32_t>, int>> cache;
  auto& [prims, tries] = cache[f];
  if (!prims.empty() || tries >= 8) return prims;
  ++tries;
  std::vector<uint32_t> actors;
  if (const uint32_t arr = PropRecord(f, "FogVolumeActors")) {
    const uint32_t at = f + U32(arr + 0x64);
    const uint32_t d = U32(at), cnt = U32(at + 4);
    for (uint32_t k = 0; Readable(d) && k < cnt && k < 16; ++k)
      if (IsObject(U32(d + 4 * k))) actors.push_back(U32(d + 4 * k));
  }
  if (actors.empty() || !FindObjectTable()) return prims;
  const uint32_t data = U32(g_objects), count = U32(g_objects + 4);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t o = U32(data + 4 * i);
    if (!o || std::find(actors.begin(), actors.end(), U32(o + 0x28)) == actors.end()) continue;
    if (Classify(U32(o + 0x34)).kind == Kind::kNone || !g_off.bounds.ok()) continue;
    const uint32_t b = o + g_off.bounds.offset;
    if (F32(b + 12) > 0.f) prims.push_back(o);
  }
  return prims;
}

// B-310: fog volumes as n1 reads them (HybridLighting::fogvols, 12 floats each: center xyz, kind; half extents or radius,
// density; colour, 0; Y-up world = UE (x, z, y)). Constant-density volumes only, bounded by the primitive the game
// added them with (its world bounds: a box, or a sphere for the sphere mesh). Volumes without a primitive are skipped.
bool FogVolumesOn() {
  static const bool on = [] {
    const char* v = std::getenv("BOTS_N1_FOGVOL");
    return !(v && v[0] == '0');
  }();
  return on;
}
void FogVolumesBin(std::vector<float>& out, std::vector<uint32_t>& meshes) {
  out.clear();
  meshes.clear();
  if (!FogVolumesOn() || !g_off.bounds.ok()) return;
  for (uint32_t f : g_extras.fog) {
    if (out.size() >= 8 * 12) break;
    if (!IsObject(f) || std::strcmp(ClassName(f), "FogVolumeConstantDensityComponent")) continue;
    const uint32_t cls = U32(f + 0x34);
    static std::unordered_map<uint32_t, std::array<FieldEx, 4>> layouts;
    auto [it, fresh] = layouts.try_emplace(cls);
    auto& L = it->second;
    if (fresh) {
      const char* names[4] = {"bEnabled", "Density", "ApproxFogLightColor", "StartDistance"};
      for (int i = 0; i < 4; ++i) L[i] = FindEx(cls, names[i]);
    }
    if (!FieldB(f, L[0])) continue;
    float col[3];
    Triple(f, L[2], col);
    const float density = FieldF(f, L[1], 0.f);
    if (!(density > 0.f) || std::isnan(col[0])) continue;
    const std::vector<uint32_t> prims = FogVolumePrims(f);
    for (uint32_t o : prims) {
      if (out.size() >= 8 * 12) break;
      if (!IsObject(o)) continue;
      const uint32_t b = o + g_off.bounds.offset;
      const float ox = F32(b), oy = F32(b + 4), oz = F32(b + 8), ex = F32(b + 12), ey = F32(b + 16), ez = F32(b + 20),
                  r = F32(b + 24);
      if (!(ex > 0.f && ey > 0.f && ez > 0.f)) continue;
      std::string mesh;
      if (g_off.static_mesh_ref.ok()) mesh = Path(U32(o + g_off.static_mesh_ref.offset));
      const bool sphere = mesh.find("Sphere") != std::string::npos;
      const float v[12] = {ox, oz, oy, sphere ? 1.f : 0.f, sphere ? r : ex, ez, ey, density, col[0], col[1], col[2], 0.f};
      out.insert(out.end(), v, v + 12);
      meshes.push_back(o);
    }
  }
  if (std::getenv("BOTS_N1_FOGLOG")) {
    static std::vector<float> last;
    if (last != out) {
      last = out;
      REXLOG_INFO("scenefeed fogvol feed: {} volumes", out.size() / 12);
      for (size_t k = 0; k + 12 <= out.size(); k += 12)
        REXLOG_INFO("scenefeed fogvol feed: kind {} c ({:.0f} {:.0f} {:.0f}) e ({:.0f} {:.0f} {:.0f}) d {} col ({} {} {})",
                    out[k + 3], out[k], out[k + 1], out[k + 2], out[k + 4], out[k + 5], out[k + 6], out[k + 7], out[k + 8],
                    out[k + 9], out[k + 10]);
    }
  }
}

enum : uint32_t { kPfUber = 1, kPfGod = 2, kPfLsBloom = 4, kPfLsBalance = 8, kPfLsScene = 16, kPfLsTone = 32, kPfLast = 64, kPfUberDiffKernel = 128 };
constexpr uint32_t kMaxPostMaterials = 15;  // post flags bits 24..27: how many MaterialEffect paths follow material_effect
constexpr uint32_t kMaxPostParams = 32;     // B-266: scalar parameters fed for all post materials together

// B-266: n1 draws the game's post-process materials (Gangsta Fire, the low-health and death effects) from their live
// scalar parameters. BOTS_N1_POST_MATS=0 feeds none (and n1 then draws none).
bool PostMatsOn() {
  static const bool on = [] {
    const char* v = std::getenv("BOTS_N1_POST_MATS");
    return !(v && v[0] == '0');
  }();
  return on;
}

// Where a MaterialInstanceConstant class keeps ScalarParameterValues (FScalarParameterValue: ParameterName,
// ParameterValue, ExpressionGUID), looked up once per class.
struct ScalarLayout {
  bool ok = false;
  uint32_t offset = 0, size = 0, name = 0, value = 0;
};
const ScalarLayout& ScalarParamsOf(uint32_t mic) {
  static std::unordered_map<uint32_t, ScalarLayout> layouts;
  auto [it, fresh] = layouts.try_emplace(U32(mic + 0x34));
  if (fresh) {
    const uint32_t rec = PropRecord(mic, "ScalarParameterValues");
    const uint32_t inner = rec ? U32(rec + 0x84) : 0;  // UArrayProperty Inner: a StructProperty
    const uint32_t st = Readable(inner) ? U32(inner + 0x84) : 0;
    if (Readable(st)) {
      const Field name = FindProp(st, "ParameterName"), value = FindProp(st, "ParameterValue");
      const uint32_t size = U32(inner + 0x48);
      if (name.ok() && value.ok() && size && size <= 0x200)
        it->second = ScalarLayout{true, U32(rec + 0x64), size, name.offset, value.offset};
    }
  }
  return it->second;
}

// cooked material instances whose scalar parameters the game changes in place (the focus highlight: `Activated`
// goes 0 -> 1 on the poster's shared instance, and every object drawn with it lights up). A cooked file holds only the
// unfocused value, so the feed watches the cooked instances of the meshes it feeds (the mesh's own materials and the
// component's Materials), compares their scalar parameters with the cooked ones (Activated against its cooked 0, others against the first read), and names every instance whose
// live scalars differ as a material variant (HybridScene::live_materials); n1 draws each section that uses the
// instance with it, whichever object it belongs to. Per frame it reads only the instances a fed component names, and a
// parameter array only when its hash changed. BOTS_N1_FOCUS=0: off; BOTS_N1_LIVE_PARAMS=all also follows every other scalar (default: Activated only).
struct MicWatch {
  uint32_t mic = 0, name = 0, cls = 0;  // the object, and its name and class words (a freed one no longer matches)
  const char* base = nullptr;           // interned cooked path
  std::vector<bots::livemic::Param> first;  // the parameters when the feed first saw it
  uint64_t fp = 0;                      // hash of the parameter array words last read
  uint64_t stamp = 0;                   // last walk that fed a component using it
  const char* variant = nullptr;        // "<base>?&s:..." while the live values differ from `first`
  bots::livemic::ChurnGuard churn;
  uint32_t checked_data = 0, checked_n = 0;  // the parameter array Mapped() last accepted
  bool dead = false, muted = false;
};

bots::livemic::Mode LiveMicMode() {
  static const bots::livemic::Mode mode =
      bots::livemic::ModeFrom(std::getenv("BOTS_N1_FOCUS"), std::getenv("BOTS_N1_LIVE_PARAMS"), bots::livemic::Mode::kActivated);
  return mode;
}
bool LiveMicLog() {
  static const bool on = [] {
    const char* v = std::getenv("BOTS_N1_LIVEMIC_LOG");
    return v && *v && *v != '0';
  }();
  return on;
}

// The scalar parameters of a MaterialInstanceConstant's own array and a hash of the words they came from.
uint64_t ReadScalars(uint32_t mic, std::vector<bots::livemic::Param>* out, MicWatch* w = nullptr) {
  uint64_t h = 1469598103934665603ull;
  const ScalarLayout& l = ScalarParamsOf(mic);
  if (!l.ok) return h;
  const uint32_t data = U32(mic + l.offset), n = std::min<uint32_t>(U32(mic + l.offset + 4), 32);
  h = bots::livemic::Mix(h, data), h = bots::livemic::Mix(h, n);
  // The array is checked when its address or length changes, not every frame.
  if (!w || w->checked_data != data || w->checked_n != n) {
    if (!Mapped(data, n * l.size)) return h;
    if (w) w->checked_data = data, w->checked_n = n;
  }
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t e = data + k * l.size, nm = U32(e + l.name), bits = U32(e + l.value);
    h = bots::livemic::Mix(bots::livemic::Mix(h, nm), bits);
    if (out) out->push_back({NameText(nm), F32(e + l.value)});
  }
  return h;
}

// Every cooked material instance the feed has watched, in a deque so the pointers in LiveComponent::mics stay valid. Dead
// watches (an instance the engine freed) are flagged but never dropped: a chapter feeds a few hundred at most, each a few
// dozen bytes, and a reload keeps them until the process ends. Revisit if a level streams instances in and out.
std::deque<MicWatch> g_mic_watches;
std::unordered_map<uint32_t, MicWatch*> g_mic_by_object;
std::vector<MicWatch*> g_mic_active;  // watches a component fed in the current walk
uint64_t g_mic_walk = 0;

// The watch of material `m` when it is a cooked MaterialInstanceConstant (created on first sight), else null.
MicWatch* MicWatchFor(uint32_t m) {
  if (!Mapped(m, 0x40) || !IsObject(m) || std::strcmp(ClassName(m), "MaterialInstanceConstant")) return nullptr;
  auto it = g_mic_by_object.find(m);
  if (it != g_mic_by_object.end()) {
    MicWatch* w = it->second;
    if (!w->dead && w->name == U32(m + 0x2C) && w->cls == U32(m + 0x34)) return w;
    g_mic_by_object.erase(it);  // the address now holds something else (or the instance is gone): look again
  }
  const std::string path = Path(m);
  if (RuntimeObject(path)) return nullptr;  // run-time instances already carry their parameters in the path
  MicWatch& w = g_mic_watches.emplace_back();
  w.mic = m, w.name = U32(m + 0x2C), w.cls = U32(m + 0x34), w.base = Intern(path);
  w.fp = ReadScalars(m, &w.first, &w);
  g_mic_by_object[m] = &w;
  if (LiveMicLog())
    for (const auto& q : w.first)
      if (bots::livemic::SameName(q.name, "Activated"))
        REXLOG_INFO("scenefeed: watching {} at {:08X}, Activated read {} on first sight", w.base, m, q.value);
  return &w;
}

// The materials of a StaticMesh's first LOD, from the engine's own structures: UStaticMesh +0x3C LODModels (a
// TIndirectArray: data, num, max) -> FStaticMeshRenderData, whose Elements TArray sits at +0x100, FStaticMeshElement
// stride 0x40 with the material first. Every step is checked; a mesh that doesn't fit gives nothing (n1 then draws as
// before). Layout read from a running game (posters, coins); the first mesh that fails is logged.
void MeshMaterials(uint32_t mesh, std::vector<uint32_t>& out) {
  static bool failed_logged = false;
  // Coverage of the layout check: distinct fed static meshes (by address) that pass / fail it. BOTS_N1_LIVEMIC_LOG=1
  // logs the running count each time a new mesh is seen.
  static std::unordered_set<uint32_t> counted;
  static uint32_t passed = 0, failed = 0;
  const auto count_mesh = [&](bool pass) {
    if (!counted.insert(mesh).second) return;
    ++(pass ? passed : failed);
    if (LiveMicLog())
      REXLOG_INFO("scenefeed: live material mesh layout coverage: {} of {} fed static meshes validate", passed, passed + failed);
  };
  const bool mesh_ok = Mapped(mesh, 0x48);
  const uint32_t lods = mesh_ok ? U32(mesh + 0x3C) : 0, nlods = mesh_ok ? U32(mesh + 0x40) : 0,
                 maxlods = mesh_ok ? U32(mesh + 0x44) : 0;
  bool ok = mesh_ok && Mapped(lods, 4) && nlods >= 1 && nlods <= 8 && maxlods >= nlods;
  const uint32_t render = ok ? U32(lods) : 0;
  const bool render_ok = ok && Mapped(render, 0x10C);
  const uint32_t elems = render_ok ? U32(render + 0x100) : 0;
  const uint32_t count = render_ok ? U32(render + 0x104) : 0, max = render_ok ? U32(render + 0x108) : 0;
  ok = render_ok && count >= 1 && count <= 64 && max >= count && Mapped(elems, 0x40 * count);
  count_mesh(ok);
  if (!ok) {
    if (!failed_logged) {
      failed_logged = true;
      REXLOG_INFO("scenefeed: live material instances: mesh {} has no readable LOD0 elements (lods {} at {:08X})",
                  Path(mesh), nlods, lods);
    }
    return;
  }
  for (uint32_t i = 0; i < count; ++i) out.push_back(U32(elems + 0x40 * i));
}

// The watches a component draws with, found when its mesh or Materials change.
void WatchComponentMics(std::vector<MicWatch*>& mics, uint32_t mesh, uint32_t mats, uint32_t mat_count) {
  mics.clear();
  if (LiveMicMode() == bots::livemic::Mode::kOff) return;
  static std::vector<uint32_t> found;
  found.clear();
  MeshMaterials(mesh, found);
  if (mat_count && mat_count <= 64 && Mapped(mats, 4 * mat_count))
    for (uint32_t i = 0; i < mat_count; ++i) found.push_back(U32(mats + 4 * i));
  for (uint32_t m : found)
    if (MicWatch* w = MicWatchFor(m); w && std::find(mics.begin(), mics.end(), w) == mics.end()) mics.push_back(w);
}

// Re-reads a watched instance's parameters when their hash changed and sets its variant.
void RefreshMicWatch(MicWatch& w) {
  if (!Mapped(w.mic, 0x40) || !IsObject(w.mic) || U32(w.mic + 0x2C) != w.name || U32(w.mic + 0x34) != w.cls) {
    w.dead = true, w.variant = nullptr;
    return;
  }
  if (w.muted) return;
  const uint64_t fp = ReadScalars(w.mic, nullptr, &w);
  if (fp == w.fp) return;
  w.fp = fp;
  std::vector<bots::livemic::Param> live;
  ReadScalars(w.mic, &live, &w);
  const std::string suffix = bots::livemic::Suffix(LiveMicMode(), w.first, live);
  if (LiveMicLog())
    REXLOG_INFO("scenefeed: live material {} changed: [{}]", w.base, suffix);
  if (suffix.empty()) {
    w.variant = nullptr;
  } else if (w.churn.Allow(g_mic_walk)) {
    w.variant = InternMaterial(std::string(w.base) + "?" + suffix);
  } else {
    // A parameter the game drives every frame (a fade): n1 would build a variant per frame. Back to the cooked look.
    w.muted = true, w.variant = nullptr;
    REXLOG_INFO("scenefeed: live material {} changes too often; drawn as cooked from here on", w.base);
  }
}

// The parameter arrays PostBin last read, so a lighting build between its every-16th post reads can tell that the
// chain or a parameter changed (PostQuick) and read the post again at once: Gangsta Fire ramps PARAMAmount over 0.25 s.
struct PostSpan {
  uint32_t mic, offset, size;
};
std::vector<PostSpan> g_post_spans;

// A post material's scalar parameters up its MaterialInstanceConstant chain (the outermost value of a name wins).
void PostParams(HybridLighting& out, uint32_t mat, uint32_t index) {
  std::vector<uint32_t> seen;
  for (int depth = 0; depth < 8 && IsObject(mat) && !std::strcmp(ClassName(mat), "MaterialInstanceConstant"); ++depth) {
    const ScalarLayout& l = ScalarParamsOf(mat);
    if (l.ok) {
      g_post_spans.push_back({mat, l.offset, l.size});
      const uint32_t data = U32(mat + l.offset), n = U32(mat + l.offset + 4);
      for (uint32_t k = 0; Readable(data) && k < n && k < 16; ++k) {
        const uint32_t e = data + k * l.size, nm = U32(e + l.name);
        if (std::find(seen.begin(), seen.end(), nm) != seen.end()) continue;
        seen.push_back(nm);
        if (out.post_params.size() >= kMaxPostParams) return;
        if (const char* name = Intern(NameText(nm))) out.post_params.push_back({index, name, F32(e + l.value)});
      }
    }
    mat = PropU32(mat, "Parent");
  }
}

uint32_t PlayerPostChain() {
  const uint32_t engine = Engine();
  const Field players = IsObject(engine) ? Prop(engine, "GamePlayers") : Field{};
  const uint32_t lp =
      players.ok() && U32(engine + players.offset + 4) ? U32(U32(engine + players.offset)) : 0;
  return IsObject(lp) ? PropU32(lp, "PlayerPostProcess") : 0;
}

// B-266: a hash of the post chain's effect list and of the post materials' scalar parameter bytes. Cheap (no name
// lookups), so it runs on every lighting build.
uint64_t PostQuick() {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&h](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
  const uint32_t chain = PlayerPostChain();
  mix(chain);
  if (IsObject(chain)) {
    const Field effects = Prop(chain, "Effects");
    const uint32_t data = effects.ok() ? U32(chain + effects.offset) : 0, n = effects.ok() ? U32(chain + effects.offset + 4) : 0;
    mix(data), mix(n);
    for (uint32_t i = 0; Readable(data) && i < n && i < 32; ++i) mix(U32(data + 4 * i));
  }
  for (const PostSpan& sp : g_post_spans) {
    if (!IsObject(sp.mic)) continue;
    const uint32_t data = U32(sp.mic + sp.offset), n = std::min<uint32_t>(U32(sp.mic + sp.offset + 4), 16);
    mix(data), mix(n);
    if (!Readable(data)) continue;
    for (uint32_t i = 0; i + 4 <= n * sp.size; i += 4) mix(U32(data + i));
  }
  return h;
}

// B-313: the hybrid frame skips FSceneRenderer::Render, so SfGodRaysEffect's per-view update never runs and its
// vTextureSpaceLightPoint / fExposureInterpolator stay at their initial values. Project the nearest SfGodLight
// actor's location with the same FSceneView we publish to n1 (texture space, y down).
bool GodLightPoint(const HybridCamera& cam, float (&screen)[2], bool compare) {
  static std::vector<std::pair<uint32_t, uint32_t>> lights;  // UObject and its slot, checked after level unloads
  static std::unordered_map<uint32_t, bool> is_light;
  static auto last_scan = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  if (now - last_scan > std::chrono::seconds(2) && FindObjectTable()) {
    last_scan = now;
    lights.clear();
    const uint32_t data = U32(g_objects), count = U32(g_objects + 4);
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t o = U32(data + 4 * i);
      if (!o) continue;
      const uint32_t c = U32(o + 0x34);
      auto [it, fresh] = is_light.try_emplace(c, false);
      if (fresh) it->second = Readable(c) && std::string_view(ClassName(o)) == "SfGodLight";
      if (it->second && Path(o).find("Default__") == std::string::npos) lights.emplace_back(o, i);  // not the class default object
    }
  }
  static size_t seen = ~size_t(0);
  const bool log_lights = compare && seen != lights.size();
  static FieldEx loc;
  std::array<float, 3> nearest{};
  float best = 1e30f;
  bool found = false;
  for (const auto& [a, index] : lights) {
    if (!AliveAt(a, index) || ClassName(a) != std::string_view("SfGodLight")) continue;
    if (!loc.ok()) loc = FindEx(U32(a + 0x34), "Location");
    if (!loc.ok()) break;
    const std::array<float, 3> w = {F32(a + loc.offset), F32(a + loc.offset + 4), F32(a + loc.offset + 8)};
    if (log_lights) REXLOG_INFO("god light {} at {} {} {}", Path(a), w[0], w[1], w[2]);
    const float dx = w[0] - cam.location[0], dy = w[1] - cam.location[1], dz = w[2] - cam.location[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    if (!(d2 < best)) continue;
    best = d2;
    nearest = w;
    found = true;
  }
  if (log_lights) {
    seen = lights.size();
    REXLOG_INFO("god lights: {}", seen);
  }
  if (!found) return false;

  const auto& [x, y, z] = nearest;
  const float* m = cam.view_proj;
  const float cx = x * m[0] + y * m[4] + z * m[8] + m[12];
  const float cy = x * m[1] + y * m[5] + z * m[9] + m[13];
  float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
  // Retail projects points behind the camera too!
  // Negative w mirrors the point.
  if (std::fabs(cw) < 1e-6f) cw = 1e-6f;
  screen[0] = cx / cw * 0.5f + 0.5f;
  screen[1] = 0.5f - cy / cw * 0.5f;
  return std::isfinite(screen[0]) && std::isfinite(screen[1]);
}

uint32_t GodEffect() {
  const uint32_t chain = PlayerPostChain();
  if (!IsObject(chain)) return 0;
  const Field effects = Prop(chain, "Effects");
  if (!effects.ok()) return 0;
  const uint32_t data = U32(chain + effects.offset), n = U32(chain + effects.offset + 4);
  uint32_t effect = 0;
  for (uint32_t i = 0; Readable(data) && i < n && i < 32; ++i) {
    const uint32_t e = U32(data + 4 * i);
    if (IsObject(e) && ClassName(e) == std::string_view("SfGodRaysEffect") && PropBool(e, "Enabled")) effect = e;
  }
  return effect;
}

bool GodRayOccluder(uint32_t component) {
  // The retail world prepass walks the visible static mesh bitset before testing the primitive's occluder flag
  // (82BB0104-82BB01A4). MeshComponent and ModelComponent supply bUseAsOccluder in their cooked defaults.
  return g_off.use_as_occluder.ok() && (U32(component + g_off.use_as_occluder.offset) & g_off.use_as_occluder.mask) &&
         g_off.depth_priority.ok() && *Raw(component + g_off.depth_priority.offset) == 1;  // SDPG_World
}

// The player's post chain and blended settings (LightsPostJson's `post`), as raw numbers.
void PostBin(HybridLighting& out) {
  HybridPost& p = out.post;
  std::memset(&p, 0, sizeof(p));
  const float nan = std::nanf("");
  p.material_effect = kHybridNone;
  p.uber_bloom_scale = p.uber_bloom_threshold = p.ls_bloom_scale = p.ls_bloom_threshold = nan;
  p.desaturation = p.tone_min = p.tone_max = p.tone_scale = nan;
  for (float& v : p.balance) v = 255.f;
  for (int i = 0; i < 3; ++i) p.shadows[i] = p.midtones[i] = p.highlights[i] = nan;
  for (float& v : p.god) v = nan;
  for (float& v : p.uber_dof) v = nan;
  p.present = 1;
  out.post_materials.clear();
  out.post_params.clear();
  g_post_spans.clear();
  const uint32_t engine = Engine();
  const uint32_t players = IsObject(engine) ? PropRecord(engine, "GamePlayers") : 0;
  const uint32_t lp = players && U32(engine + U32(players + 0x64) + 4) ? U32(U32(engine + U32(players + 0x64))) : 0;
  const uint32_t chain = IsObject(lp) ? PropU32(lp, "PlayerPostProcess") : 0;
  if (IsObject(chain)) {
    const Field effects = Prop(chain, "Effects");
    const uint32_t data = effects.ok() ? U32(chain + effects.offset) : 0, n = effects.ok() ? U32(chain + effects.offset + 4) : 0;
    static uint32_t dbg_chain = 0;
    const bool dbg = std::getenv("BOTS_N1_POST_LOG") && chain != dbg_chain;
    if (dbg) {
      dbg_chain = chain;
      REXLOG_INFO("post chain {} ({} effects)", Path(chain), n);
    }
    for (uint32_t i = 0; Readable(data) && i < n && i < 32; ++i) {
      const uint32_t e = U32(data + 4 * i);
      if (!IsObject(e)) continue;
      const uint32_t cls = U32(e + 0x34);
      const std::string_view name = ClassName(e);
      if (dbg) {
        const FieldEx m = FindEx(cls, "Material");
        const uint32_t mat = m.ok() ? U32(e + m.offset) : 0;
        REXLOG_INFO("  effect {} {} show {} mat {}", name, Path(e), FieldB(e, FindEx(cls, "bShowInGame")),
                    IsObject(mat) ? Path(mat) : std::string("-"));
      }
      if (name == "SfUberPostProcessEffect") {
        p.flags |= kPfUber;
        p.uber_bloom_scale = FieldF(e, FindEx(cls, "BloomScale"), nan);
        p.uber_bloom_threshold = FieldF(e, FindEx(cls, "BloomThreshold"), nan);
        const char* dof[7] = {"BloomKernelSize", "BlurKernelSize",    "FalloffExponent", "MaxNearBlurAmount",
                              "MaxFarBlurAmount", "FocusInnerRadius", "FocusDistance"};
        for (int k = 0; k < 7; ++k) p.uber_dof[k] = FieldF(e, FindEx(cls, dof[k]), nan);
        if (FieldB(e, FindEx(cls, "UseDifferentKernelForBloom"))) p.flags |= kPfUberDiffKernel;
      } else if (name == "MaterialEffect") {
        // Every shown one (B-227): the chain can hold the level's grade and an inserted fire-damage effect; keeping
        // only the last lost the grade. n1 draws the ones it implements.
        if (!FieldB(e, FindEx(cls, "bShowInGame"))) continue;
        const FieldEx m = FindEx(cls, "Material");
        const uint32_t mat = m.ok() ? U32(e + m.offset) : 0;
        if (IsObject(mat) && out.post_materials.size() < kMaxPostMaterials)
          if (const char* path = Intern(Path(mat))) {
            out.post_materials.push_back(path);
            if (PostMatsOn()) PostParams(out, mat, uint32_t(out.post_materials.size() - 1));
          }
      } else if (name == "SfGodRaysEffect") {
        if (dbg)
          REXLOG_INFO("  god rays enabled {} exposure {} eased {} magnitude {} decay {} light {} {}", FieldB(e, FindEx(cls, "Enabled")),
                      FieldF(e, FindEx(cls, "Exposure"), nan), FieldF(e, FindEx(cls, "fExposureInterpolator"), nan),
                      FieldF(e, FindEx(cls, "RayMagnitude"), nan),
                      FieldF(e, FindEx(cls, "DecayPerSample"), nan), FieldF(e, FindEx(cls, "vTextureSpaceLightPointX"), nan),
                      FieldF(e, FindEx(cls, "vTextureSpaceLightPointY"), nan));
        if (!FieldB(e, FindEx(cls, "Enabled"))) continue;
        p.flags |= kPfGod;
        // The view supplies the light point and eased exposure. The post feed carries the effect's parameters.
        p.god[1] = FieldF(e, FindEx(cls, "DecayPerSample"), nan);
        p.god[2] = FieldF(e, FindEx(cls, "RayMagnitude"), nan);
        float c[3];
        Triple(e, FindEx(cls, "ModulateRayColour"), c);
        for (int k = 0; k < 3; ++k) p.god[3 + k] = std::isnan(c[k]) ? 255.f : c[k];
      }
    }
  }
  // B-393: the pause menu's blur and tint are its own scene's post chain (UI_IngameMenus.PausePPEffect), applied in the
  // menu's render, which the New renderer never sees; naming PauseMAT in the chain makes n1 draw them (postmat.rs).
  // C1HUD.OpenedPauseScene is set while the menu is up (a plain `Pause`, a cutscene or a loading screen leave it empty).
  if (IsObject(lp) && out.post_materials.size() < kMaxPostMaterials) {
    const uint32_t pc = PropU32(lp, "Actor"), hud = IsObject(pc) ? PropU32(pc, "myHUD") : 0;
    static const bool pause_fx = [] {
      const char* v = std::getenv("BOTS_N1_PAUSE_FX");
      return !(v && v[0] == '0');
    }();
    if (pause_fx && IsObject(hud) && IsObject(PropU32(hud, "OpenedPauseScene"))) out.post_materials.push_back(Intern("UI_IngameMenus.PauseMAT"));
  }
  if (!IsObject(lp)) return;
  const FieldEx cur = FindEx(U32(lp + 0x34), "CurrentPPInfo");
  const FieldEx last = Member(cur, "LastSettings");
  if (!last.ok()) return;
  const uint32_t s = lp + cur.offset + last.offset, sc = last.sub;
  p.flags |= kPfLast;
  if (FieldB(s, FindEx(sc, "bEnableBloom"))) p.flags |= kPfLsBloom;
  p.ls_bloom_scale = FieldF(s, FindEx(sc, "Bloom_Scale"), nan);
  p.ls_bloom_threshold = FieldF(s, FindEx(sc, "Bloom_Threshold"), nan);
  if (FieldB(s, FindEx(sc, "bEnableColourBalanceEffect"))) {
    p.flags |= kPfLsBalance;
    const char* names[3] = {"ColourBalance_Shadows", "ColourBalance_Midtones", "ColourBalance_Highlights"};
    for (int i = 0; i < 3; ++i) {
      float c[3];
      Triple(s, FindEx(sc, names[i]), c);
      for (int k = 0; k < 3; ++k) p.balance[3 * i + k] = std::isnan(c[k]) ? 255.f : c[k];
    }
  }
  if (FieldB(s, FindEx(sc, "bEnableSceneEffect"))) {
    p.flags |= kPfLsScene;
    p.desaturation = FieldF(s, FindEx(sc, "Scene_Desaturation"), nan);
    Triple(s, FindEx(sc, "Scene_Shadows"), p.shadows);
    Triple(s, FindEx(sc, "Scene_MidTones"), p.midtones);
    Triple(s, FindEx(sc, "Scene_HighLights"), p.highlights);
  }
  if (FieldB(s, FindEx(sc, "bEnableToneMappingEffect"))) p.flags |= kPfLsTone;
  p.tone_min = FieldF(s, FindEx(sc, "ToneMapping_MinLuminosity"), nan);
  p.tone_max = FieldF(s, FindEx(sc, "ToneMapping_MaxLuminosity"), nan);
  p.tone_scale = FieldF(s, FindEx(sc, "ToneMapping_BrightnessScale"), nan);
}

bool SameLights(const HybridLighting& a, const HybridLighting& b) {
  return a.lights.size() == b.lights.size() && a.sh == b.sh && a.paths == b.paths && a.light_guids == b.light_guids &&
         a.light_channels == b.light_channels &&
         (a.lights.empty() || !std::memcmp(a.lights.data(), b.lights.data(), a.lights.size() * sizeof(HybridLight)));
}
}  // namespace

namespace {
// The frame's particle emitters: every drawable emitter instance of the attached ParticleSystemComponents, with its
// live particles copied out of guest memory (see FParticleEmitterInstance above for the layout).
// UE3 skips a primitive whose bounds centre is farther from the view than its cull distance (CullDistance, or the
// CachedCullDistance a cull-distance volume gave it; the smaller when both are set; later engines call these
// MaxDrawDistance), though the game still ticks it: distant fires, props and decals the level designers cut.
float g_last_cull_limit = 0, g_last_cull_dist = 0;  // BOTS_N1_SKIPLOG: what the last test used
bool BeyondDrawDistance(uint32_t c, const Camera& cam) {
  g_last_cull_limit = g_last_cull_dist = 0;
  if (!cam.ok || !g_off.bounds.ok()) return false;
  float limit = 0;
  for (const Field* f : {&g_off.cull_dist, &g_off.cached_cull}) {
    if (!f->ok()) continue;
    const float v = F32(c + f->offset);
    if (v > 0 && std::isfinite(v) && (limit == 0 || v < limit)) limit = v;
  }
  if (limit == 0) return false;
  const uint32_t b = c + g_off.bounds.offset;
  const float dx = F32(b) - cam.location[0], dy = F32(b + 4) - cam.location[1], dz = F32(b + 8) - cam.location[2];
  g_last_cull_limit = limit, g_last_cull_dist = std::sqrt(dx * dx + dy * dy + dz * dz);
  return dx * dx + dy * dy + dz * dz > limit * limit;
}

// BOTS_N1_SKIPLOG=<min radius>: log, for every static or skeletal primitive whose bounds sphere is at least that big
// (uu; 0 = all), each change of why the feed leaves it out (or feeds it): hidden component, hidden owner, beyond the
// cull distance, unreadable mesh. B-274: a vanishing floor needs "was it fed, and if not, why" per frame.
enum SkipReason : uint8_t { kFed, kHiddenComponent, kHiddenOwner, kBeyondDistance, kNoMesh };
const char* SkipName(uint8_t r) {
  static const char* n[] = {"fed", "hidden component", "hidden owner", "beyond cull distance", "mesh unreadable"};
  return n[r];
}
void NoteSkip(uint32_t c, uint8_t reason, const Camera& cam) {
  static const float min_radius = [] {
    const char* v = std::getenv("BOTS_N1_SKIPLOG");
    return v && *v ? float(std::atof(v)) : -1.0f;
  }();
  if (min_radius < 0 || !g_off.bounds.ok()) return;
  // Keyed by address, with the object's name and outer to tell a new object at a reused address (level loads free
  // and reuse components) from the one seen before: such a hit starts over instead of logging a false transition.
  struct Seen {
    uint8_t reason;
    uint32_t name, outer;
  };
  static std::unordered_map<uint32_t, Seen> last;
  static uint64_t events = 0;
  const uint32_t name = U32(c + 0x2C), outer = U32(c + 0x28);
  auto it = last.find(c);
  if (it != last.end() && (it->second.name != name || it->second.outer != outer)) last.erase(it), it = last.end();
  if (it == last.end()) {
    if (reason == kFed) {  // first sighting while fed: nothing to report
      last.emplace(c, Seen{reason, name, outer});
      return;
    }
    it = last.emplace(c, Seen{uint8_t(kFed), name, outer}).first;
  }
  if (it->second.reason == reason) return;
  const uint32_t b = c + g_off.bounds.offset;
  const float radius = F32(b + 24);
  const uint8_t was = it->second.reason;
  it->second.reason = reason;
  if (radius < min_radius) return;
  const float dx = F32(b) - cam.location[0], dy = F32(b + 4) - cam.location[1], dz = F32(b + 8) - cam.location[2];
  float cull = 0, cached = 0;
  if (g_off.cull_dist.ok()) cull = F32(c + g_off.cull_dist.offset);
  if (g_off.cached_cull.ok()) cached = F32(c + g_off.cached_cull.offset);
  REXLOG_INFO("scenefeed skip #{}: {} -> {}: {} radius {:.0f} centre ({:.0f} {:.0f} {:.0f}) cam ({:.0f} {:.0f} {:.0f}) "
              "dist {:.0f} cull {:g} cached {:g} tested: limit {:g} dist {:.0f}",
              ++events, SkipName(was), SkipName(reason), Path(c), radius, F32(b), F32(b + 4), F32(b + 8),
              cam.location[0], cam.location[1], cam.location[2], std::sqrt(dx * dx + dy * dy + dz * dz), cull, cached, g_last_cull_limit, g_last_cull_dist);
}

// Tracking: keep the primitive, light and fog lists without walking the whole object table (about 110k objects,
// 3-4 ms on a laptop CPU) every few frames. A component enters the lists when the game adds it to a scene (the hooks at
// the end of this file) or when a slow walk of 1/BOTS_N1_TRACK_SLICES of the table per frame finds it attached (a
// safety net for anything attached another way, such as a light that is attached while disabled). Every entry is
// checked every frame exactly as before (still readable, same class kind, still attached) and dropped when it fails,
// so a detached or freed component leaves the lists on the next frame. The lists are kept in object-table order (by
// UObject Index), the order the full walk produced. The first frame does one full walk.
bool Trackable(const LiveState& st, Kind kind) {
  return kind == Kind::kStatic || kind == Kind::kSkeletal || (kind == Kind::kParticle && st.particles) ||
         (kind == Kind::kSpeedTree && st.trees_on) || (kind == Kind::kDecal && st.decals_on);
}

// BOTS_FEED_PROF=1: where the game-thread feed walk spends its time (ms per frame, logged every 600 frames).
struct FeedProf {
  bool on = [] {
    const char* v = std::getenv("BOTS_FEED_PROF");
    return v && *v && *v != '0';
  }();
  double slice = 0, t_prims = 0, t_extras = 0, t_decals = 0, t_adds = 0, track = 0, loop = 0, decals = 0, decal_fp = 0, trees = 0, particles = 0, lighting = 0, total = 0;
  uint64_t frames = 0, instances = 0, decal_count = 0, decal_fps = 0, receivers = 0;
  static std::chrono::steady_clock::time_point Now() { return std::chrono::steady_clock::now(); }
  void Report() {
    if (!on || ++frames % 600) return;
    const double n = 600;
    REXLOG_INFO(
        "scenefeed prof (ms/frame): total {:.3f} track/enum {:.3f} (prims {:.3f} lights+fog {:.3f} decals {:.3f} adds {:.3f} table slice {:.3f}) prim-loop {:.3f} decals {:.3f} (fingerprints {:.3f}) "
        "trees {:.3f} particles {:.3f} lighting {:.3f}; per frame: {} instances, {} decals tracked, {} fingerprints, "
        "{} receivers",
        total / n, track / n, t_prims / n, t_extras / n, t_decals / n, t_adds / n, slice / n, loop / n, decals / n, decal_fp / n, trees / n, particles / n, lighting / n,
        instances / 600, decal_count / 600, decal_fps / 600, receivers / 600);
    slice = t_prims = t_extras = t_decals = t_adds = track = loop = decals = decal_fp = trees = particles = lighting = total = 0;
    instances = decal_count = decal_fps = receivers = 0;
  }
};
FeedProf g_prof;

// <index>: <o>'s object-table position when it was reported (from a walk of the table, or read by the add hook while
// the component was live).
bool TrackAdd(LiveState& st, uint32_t o, uint32_t index) {
  if (!AliveAt(o, index) || st.known.count(o)) return false;
  const uint32_t cls = U32(o + 0x34);
  const ClassInfo& ci = Classify(cls);
  if (ci.extra != Extra::kNone) {
    if (!Attached(o, ci, cls)) return false;
    (ci.extra == Extra::kLight ? st.lights : st.fog).push_back(o);
  } else if (ci.kind == Kind::kDecal) {
    if (!st.decals_on) return false;
    st.decals.push_back({o, index});
  } else if (Trackable(st, ci.kind)) {
    if (!g_off.scene_info.ok() || !U32(o + g_off.scene_info.offset)) return false;
    (ci.kind == Kind::kParticle    ? st.particle_prims
     : ci.kind == Kind::kSpeedTree ? st.tree_prims
                                   : st.prims)
        .push_back({o, ci.kind, index, cls, &ci});
  } else {
    return false;
  }
  st.known.emplace(o, index);
  return true;
}
// For objects just found in the table (so live, and their memory readable).
bool TrackAdd(LiveState& st, uint32_t o) { return Readable(o) && TrackAdd(st, o, U32(o + 0x04)); }

void Track(LiveState& st) {
  bool added = false;
  if (!st.tracking) {
    Times unused;
    std::vector<Primitive> all;
    Enumerate(all, unused);
    if (!g_objects) return;
    st.tracking = true;
    st.prims.clear(), st.particle_prims.clear(), st.tree_prims.clear(), st.lights.clear(), st.fog.clear();
    st.known.clear(), st.pending.clear(), st.decals.clear();
    for (uint32_t o : g_extras.lights) added |= TrackAdd(st, o);
    for (uint32_t o : g_extras.fog) added |= TrackAdd(st, o);
    for (uint32_t o : g_extras.decals) added |= TrackAdd(st, o);
    for (const Primitive& p : all) added |= TrackAdd(st, p.component, p.index);
    std::lock_guard lock(g_added_mutex);
    g_added.clear();
  }
  // Drop what was detached, freed or reused since the last frame.
  auto gone = [&st](Primitive& p) {
    const bool g = !AliveAt(p.component, p.index) || PrimClass(p).kind != p.kind ||
                   !U32(p.component + g_off.scene_info.offset);
    if (g) st.known.erase(p.component);
    return g;
  };
  const auto ahead = [](const Primitive& p) { PrefetchEntry(p.index), PrefetchComponent(p.component); };
  auto tp = FeedProf::Now();
  const auto tlap = [&tp](double& acc) {
    if (!g_prof.on) return;
    const auto now = FeedProf::Now();
    acc += Ms(tp, now);
    tp = now;
  };
  DropIf(st.prims, gone, ahead);
  DropIf(st.particle_prims, gone, ahead);
  DropIf(st.tree_prims, gone, ahead);
  tlap(g_prof.t_prims);
  auto gone_extra = [&st](uint32_t o) {
    const auto k = st.known.find(o);
    bool g = k == st.known.end() || !AliveAt(o, k->second);
    if (!g) {
      const uint32_t cls = U32(o + 0x34);
      const ClassInfo& info = Classify(cls);
      g = info.extra == Extra::kNone || !Attached(o, info, cls);
    }
    if (g) st.known.erase(o);
    return g;
  };
  std::erase_if(st.lights, gone_extra);
  std::erase_if(st.fog, gone_extra);
  tlap(g_prof.t_extras);
  std::erase_if(st.decals, [&st](const LiveDecal& d) {
    const bool g = !AliveAt(d.component, d.index) || Classify(U32(d.component + 0x34)).kind != Kind::kDecal;
    if (g) st.known.erase(d.component);
    return g;
  });
  tlap(g_prof.t_decals);
  // What the game added since the last frame.
  {
    std::vector<AddedComponent> fresh;
    {
      std::lock_guard lock(g_added_mutex);
      fresh.swap(g_added);
    }
    constexpr uint32_t kPendingFrames = 300;
    for (auto it = st.pending.begin(); it != st.pending.end();) {
      if (TrackAdd(st, it->first, it->second.index)) {
        added = true;
        it = st.pending.erase(it);
      } else if (--it->second.frames == 0 || !AliveAt(it->first, it->second.index)) {
        it = st.pending.erase(it);
      } else {
        ++it;
      }
    }
    // A burst of adds means a level is being made visible. That also attaches components no hook reports (lights
    // attached while disabled, fog volume density components; seen in a streamed lighting level at player spawn), and
    // the sliced walk would take up to BOTS_N1_TRACK_SLICES frames to find them. So for the next few frames do a full
    // walk instead (a few ms, only while a level comes in): the lists match a full walk every frame.
    constexpr size_t kBurst = 256;
    constexpr uint32_t kBurstWalks = 30;
    if (fresh.size() >= kBurst) {
      static uint32_t bursts = 0;
      if (!st.burst_walks && bursts++ < 50) REXLOG_INFO("scenefeed: {} adds in one frame, full walks for {} frames", fresh.size(), kBurstWalks);
      st.burst_walks = kBurstWalks;
    }
    for (const AddedComponent& a : fresh) {
      const uint32_t o = a.component;
      if (TrackAdd(st, o, a.index)) {
        added = true;
        st.pending.erase(o);
      } else if (!st.known.count(o) && AliveAt(o, a.index) && st.pending.size() < 4096) {
        st.pending[o] = {kPendingFrames, a.index};
      }
    }
  }
  if (st.burst_walks) {
    --st.burst_walks;
    Times unused;
    std::vector<Primitive> all;
    Enumerate(all, unused);  // refills g_extras from the walk
    uint32_t found = 0;
    for (uint32_t o : g_extras.lights) found += TrackAdd(st, o);
    for (uint32_t o : g_extras.fog) found += TrackAdd(st, o);
    for (uint32_t o : g_extras.decals) found += TrackAdd(st, o);
    for (const Primitive& p : all) found += TrackAdd(st, p.component);
    if (found) {
      added = true;
      static uint32_t logged = 0;
      if (logged++ < 20) REXLOG_INFO("scenefeed: a full walk after a burst of adds found {} component(s)", found);
    }
  }
  tlap(g_prof.t_adds);
  // The safety-net slice.
  if (FindObjectTable()) {
    const uint32_t data = U32(g_objects), count = U32(g_objects + 4);
    const uint32_t n = count / st.slice + 1;
    if (st.walk_pos >= count) st.walk_pos = 0;
    const uint32_t end = std::min(count, st.walk_pos + n);
    uint32_t found = 0;
    const auto ps0 = FeedProf::Now();
    for (uint32_t i = st.walk_pos; i < end; ++i) {
      if (g_prefetch && i + 8 < end) Prefetch(U32(data + 4 * (i + 8)) + 0x34);  // the objects are scattered
      const uint32_t o = U32(data + 4 * i);
      if (!Readable(o)) continue;
      // Most of the table is not a component TrackAdd would take: skip those on the class before the set lookup.
      const ClassInfo& info = Classify(U32(o + 0x34));
      if (info.extra == Extra::kNone && !Trackable(st, info.kind)) continue;
      if (!st.known.count(o) && TrackAdd(st, o, i)) ++found;
    }
    st.walk_pos = end;
    if (g_prof.on) g_prof.slice += Ms(ps0, FeedProf::Now());
    if (found) {
      added = true;
      static uint32_t logged = 0;
      if (logged++ < 20) REXLOG_INFO("scenefeed: the tracking walk found {} component(s) no hook reported", found);
    }
  }
  if (added) {
    auto by_index = [](const Primitive& a, const Primitive& b) { return U32(a.component + 4) < U32(b.component + 4); };
    auto by_index_u = [](uint32_t a, uint32_t b) { return U32(a + 4) < U32(b + 4); };
    std::sort(st.prims.begin(), st.prims.end(), by_index);
    std::sort(st.particle_prims.begin(), st.particle_prims.end(), by_index);
    std::sort(st.tree_prims.begin(), st.tree_prims.end(), by_index);
    std::sort(st.lights.begin(), st.lights.end(), by_index_u);
    std::sort(st.fog.begin(), st.fog.end(), by_index_u);
  }
  // BOTS_N1_TRACK_CHECK=<n>: every n frames compare the lists with a full walk and log the differences (testing).
  static const uint32_t check = [] {
    const char* v = std::getenv("BOTS_N1_TRACK_CHECK");
    return uint32_t(v && *v ? std::max(0, std::atoi(v)) : 0);
  }();
  static uint32_t check_age = 0;
  if (check && ++check_age >= check) {
    check_age = 0;
    Times unused;
    std::vector<Primitive> all;
    Enumerate(all, unused);  // also refills g_extras from the walk
    std::unordered_set<uint32_t> want;
    for (const Primitive& p : all)
      if (p.kind == Kind::kStatic || p.kind == Kind::kSkeletal || (p.kind == Kind::kParticle && st.particles) ||
          (p.kind == Kind::kSpeedTree && st.trees_on))
        want.insert(p.component);
    for (uint32_t o : g_extras.lights) want.insert(o);
    for (uint32_t o : g_extras.fog) want.insert(o);
    if (st.decals_on)
      for (uint32_t o : g_extras.decals) want.insert(o);
    uint32_t missing = 0, extra = 0, missing_pending = 0;
    for (uint32_t o : want)
      if (!st.known.count(o)) ++missing, missing_pending += st.pending.count(o);
    for (const auto& [o, index] : st.known) extra += !want.count(o);
    REXLOG_INFO("scenefeed: tracking check: {} tracked, {} in a full walk, {} missing ({} pending), {} extra",
                st.known.size(), want.size(), missing, missing_pending, extra);
    static uint32_t named = 0;
    if (missing && named < 40)
      for (uint32_t o : want)
        if (!st.known.count(o) && named++ < 40) {
          const uint32_t owner = g_off.owner.ok() ? U32(o + g_off.owner.offset) : 0;
          REXLOG_INFO("scenefeed: tracking check: missing {:08X} {} {} (owner {})", o, ClassName(o), Path(o),
                      IsObject(owner) ? Path(owner) : std::string("-"));
        }
  }
  // LightsPostJson reads g_extras.
  g_extras.lights = st.lights;
  g_extras.fog = st.fog;
}


constexpr uint32_t kMaxObjectIndex = 1u << 22;
void NoteInstance(LiveState& st, uint32_t component, uint32_t instance) {
  if (st.legacy) {
    st.inst_of[component] = instance;
    return;
  }
  const uint32_t at = U32(component + 4);
  if (at >= kMaxObjectIndex) return;
  if (at >= st.inst_slots.size()) st.inst_slots.resize(std::max<size_t>(at + 1, st.inst_slots.size() * 2));
  st.inst_slots[at] = {component, instance, st.frame};
}
bool FindInstance(const LiveState& st, uint32_t component, uint32_t& instance) {
  if (st.legacy) {
    const auto r = st.inst_of.find(component);
    if (r == st.inst_of.end()) return false;
    instance = r->second;
    return true;
  }
  if (!Readable(component)) return false;
  const uint32_t at = U32(component + 4);
  if (at >= st.inst_slots.size()) return false;
  const LiveState::InstSlot& s = st.inst_slots[at];
  if (s.component != component || s.frame != st.frame) return false;
  instance = s.index;
  return true;
}

// B-228: the attached decals that land on something drawn this frame. Static DecalActors are attached for the level's
// life; the DecalManager pools attach a component per splat (explosion scorch, bullet impacts) and detach it later.
void LiveDecals(LiveState& st, HybridScene& out) {
  struct Layout {
    Field attached, planes, location, tangent, binormal, normal, width, height, tile_x, tile_y, offset_x, offset_y,
        backface_angle, backfaces, receivers;
  };
  static std::unordered_map<uint32_t, Layout> layouts;
  if (!g_off.decal_material.ok()) return;
  for (LiveDecal& d : st.decals) {
    const uint32_t c = d.component, cls = U32(c + 0x34);
    auto [it, fresh] = layouts.try_emplace(cls);
    Layout& l = it->second;
    if (fresh) {
      l.attached = FindProp(cls, "bAttached"), l.planes = FindProp(cls, "Planes");
      l.location = FindProp(cls, "HitLocation"), l.tangent = FindProp(cls, "HitTangent");
      l.binormal = FindProp(cls, "HitBinormal"), l.normal = FindProp(cls, "HitNormal");
      l.width = FindProp(cls, "Width"), l.height = FindProp(cls, "Height");
      l.tile_x = FindProp(cls, "TileX"), l.tile_y = FindProp(cls, "TileY");
      l.offset_x = FindProp(cls, "OffsetX"), l.offset_y = FindProp(cls, "OffsetY");
      l.backface_angle = FindProp(cls, "BackfaceAngle"), l.backfaces = FindProp(cls, "bProjectOnBackfaces");
      l.receivers = FindProp(cls, "DecalReceivers");
    }
    if (!l.attached.ok() || !l.planes.ok() || !l.receivers.ok() || !l.location.ok() || !l.tangent.ok() ||
        !l.binormal.ok() || !l.normal.ok() || !l.width.ok() || !l.height.ok())
      continue;
    if (!(U32(c + l.attached.offset) & l.attached.mask)) continue;
    if (U32(c + l.planes.offset + 4) < 6 || !Readable(U32(c + l.planes.offset))) continue;
    if (g_off.hidden_game.ok() && (U32(c + g_off.hidden_game.offset) & g_off.hidden_game.mask)) continue;
    // DecalReceivers: TArray of {UPrimitiveComponent*, FDecalRenderData*}.
    const uint32_t data = U32(c + l.receivers.offset), n = std::min<uint32_t>(U32(c + l.receivers.offset + 4), 256);
    if (!n || !Readable(data)) continue;
    const uint32_t first = uint32_t(out.decal_receivers.size());
    for (uint32_t k = 0; k < n; ++k) {
      uint32_t at;
      if (FindInstance(st, U32(data + 8 * k), at)) out.decal_receivers.push_back(at);
    }
    if (out.decal_receivers.size() == first) continue;
    const uint32_t m = U32(c + g_off.decal_material.offset);
    // B-234: a material that was not made at run time never changes, so its fingerprint is read only for the ones that
    // were (the scorch and impact splats' instances).
    bool rebuild = !d.material || m != d.mat;
    if (!rebuild && (d.runtime || st.legacy)) {
      const auto pf0 = FeedProf::Now();
      const uint64_t fp = MaterialFingerprint(m);
      g_prof.decal_fp += Ms(pf0, FeedProf::Now()), ++g_prof.decal_fps;
      rebuild = fp != d.fp;
      if (rebuild) d.fp = fp;
    }
    if (rebuild) {
      bool runtime = false;
      d.mat = m, d.material = InternMaterial(MaterialPath(m, true, &runtime)), d.runtime = runtime;
      d.fp = runtime || st.legacy ? MaterialFingerprint(m) : 0;
    }
    if (!d.material) {
      out.decal_receivers.resize(first);
      continue;
    }
    HybridScene::Decal& o = out.decals.emplace_back();
    o.material = d.material;
    o.id = c;
    o.receiver_offset = first;
    o.receiver_count = uint32_t(out.decal_receivers.size()) - first;
    // Planes is a TArray<FPlane> (data, num, max), six world-space planes once the decal is attached.
    const uint32_t planes = U32(c + l.planes.offset);
    for (int i = 0; i < 24; ++i) o.planes[i] = F32(planes + 4 * i);
    for (int i = 0; i < 3; ++i) {
      o.location[i] = F32(c + l.location.offset + 4 * i);
      o.tangent[i] = F32(c + l.tangent.offset + 4 * i);
      o.binormal[i] = F32(c + l.binormal.offset + 4 * i);
      o.normal[i] = F32(c + l.normal.offset + 4 * i);
    }
    o.width = F32(c + l.width.offset), o.height = F32(c + l.height.offset);
    o.tile[0] = l.tile_x.ok() ? F32(c + l.tile_x.offset) : 1.0f;
    o.tile[1] = l.tile_y.ok() ? F32(c + l.tile_y.offset) : 1.0f;
    o.offset[0] = l.offset_x.ok() ? F32(c + l.offset_x.offset) : 0.0f;
    o.offset[1] = l.offset_y.ok() ? F32(c + l.offset_y.offset) : 0.0f;
    o.backface_angle = l.backface_angle.ok() ? F32(c + l.backface_angle.offset) : 0.001f;
    o.flags = (l.backfaces.ok() && (U32(c + l.backfaces.offset) & l.backfaces.mask)) ? 1u : 0u;
  }
}

void LiveParticles(LiveState& st, HybridScene& out, const Camera& cam, bool max_draw) {
  static Field instances;
  constexpr uint32_t kMaxRows = 24576;  // particles per frame; the renderer applies its own (lower) cap
  for (const Primitive& p : st.particle_prims) {
    const uint32_t c = p.component;
    bool hidden = g_off.hidden_game.ok() && (U32(c + g_off.hidden_game.offset) & g_off.hidden_game.mask);
    const uint32_t owner = g_off.owner.ok() ? U32(c + g_off.owner.offset) : 0;
    if (Readable(owner) && g_off.actor_hidden.ok())
      hidden |= (U32(owner + g_off.actor_hidden.offset) & g_off.actor_hidden.mask) != 0;
    if (hidden || BeyondDrawDistance(c, cam)) continue;
    if (!instances.ok()) instances = FindProp(U32(c + 0x34), "EmitterInstances");
    if (!instances.ok()) return;
    const uint32_t data = U32(c + instances.offset), n = U32(c + instances.offset + 4);
    if (!Readable(data)) continue;
    for (uint32_t i = 0; i < n && i < 64; ++i) {
      const uint32_t inst = U32(data + 4 * i);
      if (!Readable(inst)) continue;
      const uint32_t active = U32(inst + kEmitActive), stride = U32(inst + kEmitStride);
      if (!active || stride < 0x80 || stride > 0x1000 || active > 4096) continue;
      const uint32_t lod = U32(inst + kEmitLod);
      if (!IsObject(lod)) continue;
      const uint32_t material = U32(inst + kEmitMaterial);
      LiveEmitter& le = st.emitters[lod];
      static PropSite type_data_site;
      const uint32_t type_data0 = PropU32(type_data_site, lod, "TypeDataModule");
      if (le.name != U32(lod + 0x2C) || le.outer != U32(lod + 0x28) || le.material != material ||
          le.type_data != type_data0) {
        le = {};
        le.name = U32(lod + 0x2C), le.outer = U32(lod + 0x28), le.material = material, le.type_data = type_data0;
        const uint32_t required = PropU32(lod, "RequiredModule");
        const std::string type_class = IsObject(type_data0) ? ClassName(type_data0) : "";
        le.kind = type_class.empty() ? 0 : type_class.find("Mesh") != std::string::npos ? 1
                  : (st.beams_on && type_class.find("Beam2") != std::string::npos) ? 2 : -1;
        if (IsObject(required)) {
          le.align = PropByte(required, "ScreenAlignment");
          le.local_space = PropBool(required, "bUseLocalSpace");
          le.sub_h = std::max<int32_t>(1, int32_t(PropU32(required, "SubImages_Horizontal", 1)));
          le.sub_v = std::max<int32_t>(1, int32_t(PropU32(required, "SubImages_Vertical", 1)));
          le.sub_method = PropByte(required, "InterpolationMethod");
          if (PropBool(required, "bUseMaxDrawCount")) {
            le.max_draw = uint32_t(std::max<int32_t>(0, int32_t(PropU32(required, "MaxDrawCount"))));
            static int logged = 0;
            if (logged < 64 && ++logged)
              REXLOG_INFO("scenefeed: {} draws at most {} particles (MaxDrawCount)", Path(le.outer), le.max_draw);
          }
        }
        le.lock_axis = LockAxis(lod);
        le.material_path = Intern(IsObject(material) ? MaterialPath(material)
                                                      : (IsObject(required) ? MaterialPath(PropU32(required, "Material")) : ""));
        if (le.kind == 1) le.mesh_path = Intern(Path(PropU32(type_data0, "Mesh")));
      }
      if (le.kind < 0 || !le.material_path || (le.kind == 1 && !le.mesh_path)) continue;
      // B-242: UE3 hands its renderer only the first MaxDrawCount live particles (FillReplayData). Without the cap n1
      // drew the newest ones too: a fireball's youngest, brightest sprites, often right at the camera.
      const uint32_t drawn = max_draw && le.max_draw < active ? le.max_draw : active;
      if (!drawn) continue;
      const uint32_t pdata = U32(inst + kEmitData), pindex = U32(inst + kEmitIndices);
      if (!Readable(pdata) || !Readable(pindex & ~3u)) continue;
      if (out.particle_rows.size() / 15 + drawn > kMaxRows) return;
      if (le.kind == 2) {
        // B-263: a Beam2 particle's payload (from +0x80) is Source, SourceTangent, SourceStrength, Target, TargetTangent,
        // TargetStrength, ..., the length at float 19; the particle's own Location is the target. The straight beam is
        // a strip Size.X wide from Source to Target, which is what a velocity-aligned sprite is: centred on the
        // midpoint, its length the sprite's Size.Y, its direction midpoint - OldLocation (here the source).
        if (stride < 0x80 + 20 * 4) continue;
        const size_t row_start = out.particle_rows.size();
        uint32_t made = 0;
        for (uint32_t k = 0; k < drawn; ++k) {
          const uint16_t slot = uint16_t(__builtin_bswap16(*reinterpret_cast<const uint16_t*>(Raw(pindex + 2 * k))));
          const uint32_t pp = pdata + slot * stride;
          float sx[3], tx[3];
          for (int a = 0; a < 3; ++a) sx[a] = F32(pp + 0x80 + 4 * a), tx[a] = F32(pp + 0x80 + 28 + 4 * a);
          const float len = F32(pp + 0x80 + 76);
          const float dx = tx[0] - sx[0], dy = tx[1] - sx[1], dz = tx[2] - sx[2];
          const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
          // Reject a payload that isn't this layout: finite, the stored length matches the distance.
          if (!std::isfinite(dist) || !std::isfinite(len) || dist < 1.0f || dist > 20000.0f ||
              std::fabs(dist - len) > 0.02f * dist + 1.0f)
            continue;
          for (int a = 0; a < 3; ++a) out.particle_rows.push_back(0.5f * (sx[a] + tx[a]));
          for (int a = 0; a < 3; ++a) out.particle_rows.push_back(sx[a]);
          out.particle_rows.push_back(F32(pp + 0x50)), out.particle_rows.push_back(dist), out.particle_rows.push_back(0.0f);
          out.particle_rows.push_back(0.0f);
          for (uint32_t off : {0x60u, 0x64u, 0x68u, 0x6Cu}) out.particle_rows.push_back(F32(pp + off));
          out.particle_rows.push_back(F32(pp + 0x0C));
          ++made;
        }
        if (!made) continue;
        HybridScene::Emitter& e = out.emitters.emplace_back();
        e.kind = 0, e.align = 2, e.sub_h = 1, e.sub_v = 1, e.sub_method = 0, e.local_space = 0, e.lock_axis = 0;
        e.material = le.material_path, e.mesh = nullptr;
        e.count = made, e.row_offset = uint32_t(row_start), e.row_floats = 15;
        for (int k = 0; k < 3; ++k) e.origin[k] = F32(inst + kEmitLocation + 4 * k);
        if (g_off.bounds.ok()) {
          const uint32_t b = c + g_off.bounds.offset;
          e.sort_origin[0] = F32(b), e.sort_origin[1] = F32(b + 4), e.sort_origin[2] = F32(b + 8), e.sort_origin[3] = 1;
        } else {
          std::memset(e.sort_origin, 0, sizeof(e.sort_origin));
        }
        if (g_off.local_to_world.ok())
          for (int k = 0; k < 16; ++k) e.transform[k] = F32(c + g_off.local_to_world.offset + 4 * k);
        else
          std::memset(e.transform, 0, sizeof(e.transform));
        continue;
      }
      uint32_t payload_at = 0x80, payload = 0;
      if (le.kind == 1) {
        // Base has Particle.Rotation for emitters without a mesh rotation payload.
        if (const uint32_t offset = MeshRotationOffset(inst, stride)) {
          payload_at = offset;
          payload = 3;
        }
      } else if ((le.sub_h > 1 || le.sub_v > 1) && le.sub_method != 0) {
        // Sub-UV frame data [ImageH, ImageV, Interp, Image2H, Image2V], or the whole payload if the instance's offset
        // looks wrong. The renderer's search alone picked a later window (the next frame, unblended) in most emitters.
        if (const uint32_t offset = SubUVFrameOffset(inst, stride)) {
          payload_at = offset;
          payload = 5;
        } else {
          payload = (stride - 0x80) / 4;
        }
      }
      const uint32_t row_floats = 15 + payload;
      HybridScene::Emitter& e = out.emitters.emplace_back();
      e.kind = uint32_t(le.kind), e.align = le.align, e.sub_h = le.sub_h, e.sub_v = le.sub_v;
      e.sub_method = le.sub_method, e.local_space = le.local_space, e.lock_axis = le.lock_axis;
      e.material = le.material_path, e.mesh = le.mesh_path;
      e.count = drawn, e.row_offset = uint32_t(out.particle_rows.size()), e.row_floats = row_floats;
      for (int k = 0; k < 3; ++k) e.origin[k] = F32(inst + kEmitLocation + 4 * k);
      // B-247: UE3 sorts translucent primitives by the view depth of their Bounds.Origin (FBoxSphereBounds), which
      // can sit well away from the emitter location (an explosion's sparks spread its bounds); n1 orders by it.
      if (g_off.bounds.ok()) {
        const uint32_t b = c + g_off.bounds.offset;
        e.sort_origin[0] = F32(b), e.sort_origin[1] = F32(b + 4), e.sort_origin[2] = F32(b + 8), e.sort_origin[3] = 1;
      } else {
        std::memset(e.sort_origin, 0, sizeof(e.sort_origin));
      }
      // LocalToWorld for every emitter: local-space emitters are transformed by it, and UE3 scales every sprite by the
      // component's scale (Particle.Size * Scale x Scale3D x the owner's DrawScale), which it carries.
      if (g_off.local_to_world.ok())
        for (int k = 0; k < 16; ++k) e.transform[k] = F32(c + g_off.local_to_world.offset + 4 * k);
      else
        std::memset(e.transform, 0, sizeof(e.transform));
      out.particle_rows.reserve(out.particle_rows.size() + size_t(drawn) * row_floats);
      for (uint32_t k = 0; k < drawn; ++k) {
        const uint16_t slot = uint16_t(__builtin_bswap16(*reinterpret_cast<const uint16_t*>(Raw(pindex + 2 * k))));
        const uint32_t pp = pdata + slot * stride;
        for (uint32_t off : {0x10u, 0x14u, 0x18u, 0x00u, 0x04u, 0x08u, 0x50u, 0x54u, 0x58u, 0x2Cu, 0x60u, 0x64u, 0x68u,
                             0x6Cu, 0x0Cu})
          out.particle_rows.push_back(F32(pp + off));
        for (uint32_t q = 0; q < payload; ++q) out.particle_rows.push_back(F32(pp + payload_at + 4 * q));
      }
    }
  }
}
}  // namespace

// B-323 (GitHub #32): the stylized counter-kills (the skull wipe, then the parchment backdrop) are SfCore's "Merk You
// Space" effect. For the length of it the game spawns a white room mesh around the fighters, three spot lights and a
// sky light for them, draws only the fighters, the room and the kill's particles (its own visibility drops every
// level mesh: LastRenderTime stops for all of them), and swaps in a post chain (FX_MerkYouSpaceRescource.MerkSpaceWall_PP01)
// whose MaterialEffects paint the parchment from the scene colour (BKGAndGhost: parchment x 3 x desaturated scene),
// wipe in the skull (FadeIn) and burn out at the end (BurnOut). n1 reproduces none of that: it draws the level around
// the room, lights the fighters only from their (empty) light environments, so they come out black, and has no port of
// those post materials (SceneTexture, ScreenPosition), so the room's grid floor shows. That is the white grid floor and
// black fighters of #32, every time the kill camera can see past the fighters.
// While a MerkYouSpace post material is in the player's chain, the game draws its own scene (as before n1 is ready,
// B-243): the pre-1.0 renderer's picture of the moment, which is the game's. BOTS_N1_COUNTERKILL_PORT=0 turns it off.
// B-345: BOTS_N1_COUNTERKILL=native has n1 draw them instead: their post materials ported to n1 (n1ffi postmat.rs), the
// fighters lit by the kill's own lights (n1ffi light.rs), and the level culled to what the game's view of the kill
// draws (Live, KeepInKill). A kill material n1 has no pass for still goes to the game.
namespace {
std::atomic<bool> g_stylized_kill{false};
std::atomic<bool> g_kill_to_game{false};

bots::counterkill::Mode CounterKillMode() {
  static const bots::counterkill::Mode m = [] {
    const auto mode = bots::counterkill::ParseMode(std::getenv("BOTS_N1_COUNTERKILL"), std::getenv("BOTS_N1_COUNTERKILL_PORT"));
    REXLOG_INFO("n1: stylized counter-kills drawn by {}",
                mode == bots::counterkill::Mode::kNative ? "n1 (native)"
                : mode == bots::counterkill::Mode::kPort ? "the game's renderer" : "n1 without the effect (off)");
    return mode;
  }();
  return m;
}
}  // namespace

bool StylizedKillPortOn() { return CounterKillMode() != bots::counterkill::Mode::kOff; }

bool StylizedKill() { return g_stylized_kill.load(std::memory_order_acquire); }

bool StylizedKillToGame() { return g_kill_to_game.load(std::memory_order_acquire); }

void ReadMotionBlur(uint8_t* base, HybridCamera& cam) {
  g_base = base;
  cam.motion_blur = {};
  // SfUber normally leaves bFullMotionBlur set.
  // `FullMotionBlur 0` through UEngine::Exec makes the velocity pass stretch the mesh (82D1CD70).
  cam.motion_stretch = U32(0x837830FC) == 0;
  const uint32_t chain = PlayerPostChain();
  if (!IsObject(chain)) return;
  const Field effects = Prop(chain, "Effects");
  if (!effects.ok()) return;
  const uint32_t data = U32(chain + effects.offset), n = U32(chain + effects.offset + 4);
  for (uint32_t i = 0; Readable(data) && i < n && i < 32; ++i) {
    const uint32_t e = U32(data + 4 * i);
    if (!IsObject(e) || ClassName(e) != std::string_view("SfUberPostProcessEffect") || !PropBool(e, "bShowInGame"))
      continue;
    // Read the settings from the active effect.
    // Certain maps set Amount and MaxVelocity below/above class defaults.
    static constexpr const char* names[] = {"MotionBlurAmount", "MaxVelocity", "CameraRotationThreshold",
                                             "CameraTranslationThreshold"};
    static uint32_t cls = 0;
    static std::array<FieldEx, 4> fields;
    if (const uint32_t c = U32(e + 0x34); c != cls) {
      cls = c;
      for (size_t k = 0; k < fields.size(); ++k) fields[k] = FindEx(c, names[k]);
    }
    for (size_t k = 0; k < fields.size(); ++k) cam.motion_blur[k] = FieldF(e, fields[k], 0.0f);
  }
}

void UpdateGodRays(uint8_t* base, HybridCamera& cam, float delta) {
  g_base = base;
  cam.god_exposure = 0.f;
  cam.god_screen[0] = cam.god_screen[1] = 0.f;
  static uint32_t last_effect = 0;
  static float last_time = 0, eased = 0;
  const uint32_t effect = GodEffect();
  if (effect != last_effect || cam.time < last_time) {
    eased = 0;
    last_effect = effect;
  } else if (cam.time == last_time) {
    delta = 0;  // a repeated view can move the light point without advancing exposure
  }
  last_time = cam.time;
  if (!effect) return;

  static uint32_t cls = 0;
  static FieldEx exposure, speed, guest_eased, guest_x, guest_y;
  if (const uint32_t c = U32(effect + 0x34); c != cls) {
    cls = c;
    exposure = FindEx(c, "Exposure");
    speed = FindEx(c, "ExposureSpeed");
    guest_eased = FindEx(c, "fExposureInterpolator");
    guest_x = FindEx(c, "vTextureSpaceLightPointX");
    guest_y = FindEx(c, "vTextureSpaceLightPointY");
  }
  static const bool compare = std::getenv("BOTS_N1_GODCMP") != nullptr;
  // BOTS_N1_GODUPDATE=0 keeps the game's own state (right when the game renders the view itself, as in dual mode).
  static const bool use_guest_state = [] {
    const char* v = std::getenv("BOTS_N1_GODUPDATE");
    return v && v[0] == '0';
  }();
  if (!use_guest_state) {
    if (GodLightPoint(cam, cam.god_screen, compare)) {
      // B-313: SfGodRaysEffect's per-view update (vtable +0x128) sets fExposureTarget = Exposure with the point on
      // screen, Exposure / 2 within [-0.5, 1.5], else 0, and moves fExposureInterpolator toward it at ExposureSpeed
      // per second. The scene proxy takes the interpolator as its exposure and skips the pass at <= 0.
      const auto& [x, y] = cam.god_screen;
      const bool on = x >= 0 && x <= 1 && y >= 0 && y <= 1;
      const bool close_by = x >= -0.5f && x <= 1.5f && y >= -0.5f && y <= 1.5f;
      const float amount = std::max(0.f, FieldF(effect, exposure, 0.f));
      const float target = on ? amount : close_by ? amount * 0.5f : 0.f;
      const float rate = FieldF(effect, speed, 1.f);
      const float step = std::max(delta, 0.f) * (rate > 0 ? rate : 1.f);
      eased += std::clamp(target - eased, -step, step);
      cam.god_exposure = eased;
    } else {
      eased = 0;
    }
  } else {
    cam.god_exposure = std::max(0.f, FieldF(effect, guest_eased, 0.f));
    cam.god_screen[0] = FieldF(effect, guest_x, 0.f);
    cam.god_screen[1] = FieldF(effect, guest_y, 0.f);
  }
  if (compare)  // the game's state next to ours (only meaningful when the game renders the view)
    REXLOG_INFO("god cmp: game {} {} {} ours {} {} {}",
                FieldF(effect, guest_eased, 0.f), FieldF(effect, guest_x, 0.f), FieldF(effect, guest_y, 0.f),
                cam.god_exposure, cam.god_screen[0], cam.god_screen[1]);
  static const bool post_log = std::getenv("BOTS_N1_POST_LOG") != nullptr;
  if (post_log) {  // B-313: the effect's live state, when it moves
    static std::array<float, 3> last = {-99, -99, -99};
    const std::array q = {std::trunc(cam.god_exposure * 100.f), std::trunc(cam.god_screen[0] * 20.f),
                          std::trunc(cam.god_screen[1] * 20.f)};
    if (q != last) {
      last = q;
      REXLOG_INFO("god feed: exposure {} light {} {}", cam.god_exposure, cam.god_screen[0], cam.god_screen[1]);
    }
  }
}

void UpdateStylizedKill(uint8_t* base) {
  if (!StylizedKillPortOn()) return;
  g_base = base;
  // The chain and its effects' materials, compared with the last frame's: the paths are only built when they change.
  static std::array<uint32_t, 34> last{};
  std::array<uint32_t, 34> key{};
  const uint32_t engine = Engine();
  const uint32_t players = IsObject(engine) ? PropRecord(engine, "GamePlayers") : 0;
  const uint32_t lp = players && U32(engine + U32(players + 0x64) + 4) ? U32(U32(engine + U32(players + 0x64))) : 0;
  const uint32_t chain = IsObject(lp) ? PropU32(lp, "PlayerPostProcess") : 0;
  uint32_t data = 0, n = 0;
  if (IsObject(chain)) {
    const Field effects = Prop(chain, "Effects");
    if (effects.ok()) data = U32(chain + effects.offset), n = std::min<uint32_t>(U32(chain + effects.offset + 4), 32);
  }
  key[0] = chain, key[1] = n;
  for (uint32_t i = 0; Readable(data) && i < n; ++i) {
    const uint32_t e = U32(data + 4 * i);
    if (!IsObject(e) || ClassName(e) != std::string_view("MaterialEffect")) continue;
    const uint32_t cls = U32(e + 0x34);
    if (!FieldB(e, FindEx(cls, "bShowInGame"))) continue;
    const FieldEx m = FindEx(cls, "Material");
    key[2 + i] = m.ok() ? U32(e + m.offset) : 0;
  }
  if (key == last) return;
  last = key;
  bool on = false, all_ported = true;
  std::string which;
  for (uint32_t i = 0; i < n; ++i) {
    if (!IsObject(key[2 + i])) continue;
    std::string path = Path(key[2 + i]);
    if (bots::counterkill::IsKillPostMaterial(path)) {
      on = true;
      all_ported &= bots::counterkill::NativePorted(path);
      which = std::move(path);
    }
  }
  const bool to_game = bots::counterkill::KillToGame(CounterKillMode(), on, all_ported);
  if (on != g_stylized_kill.load(std::memory_order_relaxed) || to_game != g_kill_to_game.load(std::memory_order_relaxed)) {
    if (on && to_game) REXLOG_INFO("n1: stylized counter-kill ({}): the game draws its own scene until it ends", which);
    else if (on) REXLOG_INFO("n1: stylized counter-kill ({}): n1 draws it (native)", which);
    else REXLOG_INFO("n1: stylized counter-kill over: n1 draws the scene again");
  }
  g_kill_to_game.store(to_game, std::memory_order_release);
  g_stylized_kill.store(on, std::memory_order_release);
}

bool LiveAtDraw() {
  static const bool on = [] {
    const char* v = std::getenv("BOTS_N1_FEED_AT_DRAW");
    return !v || std::atoi(v) != 0;
  }();
  return on;
}

void Live(uint8_t* base) {
  HybridState* hs = FindHybridState();
  if (!hs || hs->fill.load(std::memory_order_relaxed) != 4) return;
  g_base = base;
  LiveState& st = g_live;
  Camera cam;
  uint32_t world_info = 0;
  ReadCamera(cam, world_info);
  static Field real_time;
  if (Readable(world_info) && !real_time.ok()) real_time = FindProp(U32(world_info + 0x34), "RealTimeSeconds");
  if (!real_time.ok() || !Readable(world_info)) return;
  const float rt = F32(world_info + real_time.offset);
  if (rt == st.last_real_time) {
    if (N1ViewLogOn()) {  // BOTS_N1_VIEWLOG: a second view family in the same game frame builds no scene of its own
      static std::atomic<uint32_t> skipped{0};
      const uint32_t n = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
      if (N1ViewLogGate(0x3001, 0)) REXLOG_INFO("viewlog: live skipped (same RealTimeSeconds {:.4f}), {} skips so far", rt, n);
    }
    return;
  }
  st.last_real_time = rt;
  const auto t0 = std::chrono::steady_clock::now();
  auto pm = t0;
  auto lap = [&pm](double& acc) {
    if (!g_prof.on) return;
    const auto now = FeedProf::Now();
    acc += Ms(pm, now);
    pm = now;
  };
  if (st.track) {
    Track(st);
  } else if (++st.age >= st.rescan) {
    Times unused;
    Enumerate(st.prims, unused);
    st.particle_prims.clear();
    st.tree_prims.clear();
    for (const Primitive& p : st.prims) {
      if (st.particles && p.kind == Kind::kParticle) st.particle_prims.push_back(p);
      if (st.trees_on && p.kind == Kind::kSpeedTree) st.tree_prims.push_back(p);
    }
    std::erase_if(st.prims, [](const Primitive& p) { return p.kind != Kind::kStatic && p.kind != Kind::kSkeletal; });
    st.decals.clear();
    if (st.decals_on)
      for (uint32_t o : g_extras.decals) st.decals.push_back({o, U32(o + 0x04)});
    st.age = 0;
  } else {
    auto gone = [](Primitive& p) {
      return !AliveAt(p.component, p.index) || PrimClass(p).kind != p.kind ||
             !U32(p.component + g_off.scene_info.offset);
    };
    const auto ahead = [](const Primitive& p) { PrefetchEntry(p.index), PrefetchComponent(p.component); };
    DropIf(st.prims, gone, ahead);
    DropIf(st.particle_prims, gone, ahead);
    DropIf(st.tree_prims, gone, ahead);
  }
  lap(g_prof.track);
  const bool feed_lighting = st.feed_every && st.frame % st.feed_every == 0;
  // Refresh early if the post chain or a material parameter changed (B-266).
  const bool feed_fog_post = feed_lighting &&
                            (st.lighting_builds++ % 16 == 0 ||
                             (PostMatsOn() && st.have_fog_post && PostQuick() != st.post_quick));
  float lights_ms = 0.0f;
  if (feed_lighting && !st.json_feed) {
    const auto start = std::chrono::steady_clock::now();
    st.next_light.Clear();
    LightsBin(st.next_light, st);
    if (feed_fog_post) FogVolumesBin(st.next_light.fogvols, st.fog_volume_prims);
    lights_ms = float(Ms(start, std::chrono::steady_clock::now()));
    lap(g_prof.lighting);
  }
  // B-345: in a stylized counter-kill n1 draws (native), only what the game's view of it draws: the primitives whose
  // LastRenderTime is the newest any has (KeepInKill).
  const bool kill_cull = bots::counterkill::KillCull(CounterKillMode(), StylizedKill(), StylizedKillToGame()) &&
                         g_off.last_render_time.ok();
  float kill_newest = -1e30f;
  if (kill_cull) {
    for (const auto* v : {&st.prims, &st.particle_prims, &st.tree_prims})
      for (const Primitive& p : *v) kill_newest = std::max(kill_newest, F32(p.component + g_off.last_render_time.offset));
  }
  const auto kill_culled = [&](uint32_t c) {
    return kill_cull && !bots::counterkill::KeepInKill(F32(c + g_off.last_render_time.offset), kill_newest);
  };
  HybridScene& out = st.building;
  out.instances.clear();
  if (st.legacy) st.inst_of.clear();
  out.skeletal.clear();
  out.bones.clear();
  out.materials.clear();
  ++g_mic_walk;
  g_mic_active.clear();
  size_t walk_at = 0;
  for (Primitive& p : st.prims) {
    if (g_prefetch) {
      if (walk_at + 8 < st.prims.size()) PrefetchComponent(st.prims[walk_at + 8].component);
      if (walk_at + 3 < st.prims.size()) PrefetchOwner(st.prims[walk_at + 3].component);
      ++walk_at;
    }
    const uint32_t c = p.component;
    // UE3 sends these meshes through RenderFogVolume. Their bounds are already in the fog feed.
    if (std::ranges::find(st.fog_volume_prims, c) != st.fog_volume_prims.end()) continue;
    const bool skel = p.kind == Kind::kSkeletal;
    const Field& ref = skel ? g_off.skeletal_mesh_ref : g_off.static_mesh_ref;
    if (!ref.ok()) continue;
    const uint32_t mesh = U32(c + ref.offset);
    if (!Readable(mesh)) {
      NoteSkip(c, kNoMesh, cam);
      continue;
    }
    const bool hidden_comp = g_off.hidden_game.ok() && (U32(c + g_off.hidden_game.offset) & g_off.hidden_game.mask);
    bool hidden = hidden_comp;
    const uint32_t owner = g_off.owner.ok() ? U32(c + g_off.owner.offset) : 0;
    if (Readable(owner)) {
      if (!g_off.actor) {
        g_off.actor = true;
        g_off.actor_hidden = FindProp(U32(owner + 0x34), "bHidden");
      }
      if (g_off.actor_hidden.ok()) hidden |= (U32(owner + g_off.actor_hidden.offset) & g_off.actor_hidden.mask) != 0;
    }
    if (hidden) {
      NoteSkip(c, hidden_comp ? kHiddenComponent : kHiddenOwner, cam);
      continue;
    }
    if (kill_culled(c)) continue;
    if (BeyondDrawDistance(c, cam)) {
      NoteSkip(c, kBeyondDistance, cam);
      continue;
    }
    NoteSkip(c, kFed, cam);
    if (g_suspect_on && (g_off.owner_no_see.ok() || g_off.only_owner_see.ok())) {
      // Suspect detector (log-only): the engine hides this primitive from some views (the feed doesn't model the view
      // owner), so n1 may be drawing something the game wouldn't. One line per distinct component, a few per session.
      const bool no_see = g_off.owner_no_see.ok() && (U32(c + g_off.owner_no_see.offset) & g_off.owner_no_see.mask);
      const bool only_see = g_off.only_owner_see.ok() && (U32(c + g_off.only_owner_see.offset) & g_off.only_owner_see.mask);
      if ((no_see || only_see) && g_suspect_lines < 8 && g_suspect_seen.insert(c).second) {
        ++g_suspect_lines;
        REXLOG_WARN("n1: suspicious draw (hidden-flag): fed {} {} with {}{}: mesh={} (BOTS_N1_SUSPECT=0 turns this off)",
                    skel ? "skinned" : "static", NameText(U32(c + 0x2C)), no_see ? "bOwnerNoSee " : "",
                    only_see ? "bOnlyOwnerSee" : "", Path(mesh));
      }
    }
    uint32_t mats = 0, mat_count = 0;
    if (g_off.materials.ok()) {
      mats = U32(c + g_off.materials.offset);
      mat_count = std::min<uint32_t>(U32(c + g_off.materials.offset + 4), 64);
      if (!Readable(mats)) mats = 0, mat_count = 0;
    }
    if (!p.live) p.live = &st.components[c];
    LiveComponent& lc = *p.live;
    if (lc.name != U32(c + 0x2C) || lc.outer != U32(c + 0x28) || lc.mesh != mesh || lc.mats != mats ||
        lc.mat_count != mat_count) {
      lc.name = U32(c + 0x2C), lc.outer = U32(c + 0x28), lc.mesh = mesh, lc.mats = mats, lc.mat_count = mat_count;
      lc.mesh_path = Intern(Path(mesh));
      lc.light_path = Intern(Path(c));
      lc.materials.clear();
      lc.capped.assign(mat_count, 0);
      lc.runtime = false;
      for (uint32_t i = 0; i < mat_count; ++i) {
        const std::string path = MaterialPath(U32(mats + 4 * i), true, &lc.runtime);
        lc.materials.push_back(InternMaterial(path));
        lc.capped[i] = bots::matslots::Capped(path.empty(), lc.materials[i]);
      }
      if (lc.runtime) {
        lc.fingerprints.resize(mat_count);
        for (uint32_t i = 0; i < mat_count; ++i) lc.fingerprints[i] = MaterialFingerprint(U32(mats + 4 * i));
      }
      if (!skel) WatchComponentMics(lc.mics, mesh, mats, mat_count);  // live material
    } else if (lc.runtime) {  // run-time instances: their parameters (fades, tints) can change every frame
      // Rebuild a material's path only when what it is built from changed (MaterialFingerprint); building it means
      // name lookups and string formatting for every parameter, every frame.
      // BOTS_N1_MIC_CHECK=1 builds the path anyway when the fingerprint says unchanged and counts mismatches (testing).
      static const bool mic_check = [] {
        const char* v = std::getenv("BOTS_N1_MIC_CHECK");
        return v && *v && *v != '0';
      }();
      for (uint32_t i = 0; i < mat_count; ++i) {
        const uint64_t fp = MaterialFingerprint(U32(mats + 4 * i));
        if (fp == lc.fingerprints[i]) {
          if (mic_check) {
            static uint64_t checked = 0, wrong = 0;
            wrong += InternMaterial(MaterialPath(U32(mats + 4 * i), true)) != lc.materials[i];
            if (++checked % 20000 == 0)
              REXLOG_INFO("scenefeed: MIC check: {} unchanged fingerprints, {} paths differed", checked, wrong);
          }
          continue;
        }
        lc.fingerprints[i] = fp;
        const std::string path = MaterialPath(U32(mats + 4 * i), true);
        lc.materials[i] = InternMaterial(path);
        lc.capped[i] = bots::matslots::Capped(path.empty(), lc.materials[i]);
      }
    }
    for (MicWatch* w : lc.mics)  // the cooked instances a fed component draws with are read after the walk
      if (w->stamp != g_mic_walk && !w->dead) w->stamp = g_mic_walk, g_mic_active.push_back(w);
    // The owner's light environment (characters, movers, pickups): lit by its composite lights in n1.
    const ClassInfo& info = PrimClass(p);
    if (!info.light_env_done) info.light_env_done = true, info.light_env = FindProp(p.cls, "LightEnvironment");
    const uint32_t dle = info.light_env.ok() ? U32(c + info.light_env.offset) : 0;
    if (dle != lc.dle) lc.dle = dle, lc.env_path = IsObject(dle) ? Intern(Path(dle)) : nullptr;
    if (!lc.mesh_path) continue;
    // A run-time material past the variant cap (InternMaterial): skip the primitive rather than draw it wrong. An empty
    // slot is nullptr too, but the mesh's own material draws there (B-441: a destroyed truck sets its paint instance to
    // None, and the wreck vanished).
    if (lc.runtime && bots::matslots::AnyCapped(lc.capped)) continue;
    // FPrimitiveSceneInfo requires both component flags for dynamic casting.
    // A mover can have a modulated light environment with its mesh disabled as a caster.
    const auto allows_shadow = [c](const Field& field) {
      return !field.ok() || (U32(c + field.offset) & field.mask);
    };
    const bool casts_dynamic_shadow = !lc.env_path ||
        (allows_shadow(g_off.cast_shadow) && allows_shadow(g_off.cast_dynamic_shadow));
    const uint32_t scene_info = U32(c + g_off.scene_info.offset);
    // FPrimitiveSceneInfo::UpperSkyLightColor and LowerSkyLightColor (0x74 and +0x84).
    // UE3 updates these as skylights attach/detach after the primitive's channel and volume tests.
    const auto read_sky = [scene_info](float (&sky)[2][3]) {
      if (!scene_info) return;
      for (uint32_t i = 0; i < 3; ++i) {
        sky[0][i] = F32(scene_info + 0x74 + 4 * i);
        sky[1][i] = F32(scene_info + 0x84 + 4 * i);
      }
    };
    if (skel) {  // culled by bounds in n1 (the feed's `rendered` flag flickers)
      HybridScene::Skel& sk = out.skeletal.emplace_back();
      for (int i = 0; i < 16; ++i) sk.transform[i] = F32(c + g_off.local_to_world.offset + 4 * i);
      sk.mesh = lc.mesh_path;
      sk.scene_info = scene_info;
      read_sky(sk.sky);
      if (g_off.motion_blur_scale.ok()) sk.motion_blur_scale = F32(c + g_off.motion_blur_scale.offset);
      sk.bone_offset = uint32_t(out.bones.size() / 16);
      sk.bone_count = 0;
      if (g_off.space_bases.ok()) {
        const uint32_t data = U32(c + g_off.space_bases.offset), n = U32(c + g_off.space_bases.offset + 4);
        if (Readable(data) && n <= 1024) {
          for (uint32_t i = 0; i < 16 * n; ++i) out.bones.push_back(F32(data + 4 * i));
          sk.bone_count = n;
        }
      }
      // B-265: the game updates only the current LOD's bones; n1 rebuilds the others (it draws LOD0).
      sk.lod = g_off.predicted_lod.ok() ? uint32_t(std::max(0, int32_t(U32(c + g_off.predicted_lod.offset)))) : 0;
      // B-277(e): the engine outlines a pawn in red while its mesh component has bSpecialHighlight set.
      sk.flags = g_off.special_highlight.ok()
                     ? bots::outline::SkelFlags(U32(c + g_off.special_highlight.offset), g_off.special_highlight.mask)
                     : 0;
      if (casts_dynamic_shadow) sk.flags |= HybridScene::Skel::kCastsDynamicShadow;
      if (GodRayOccluder(c)) sk.flags |= HybridScene::Skel::kGodOccluder;
      if (g_off.bounds.ok()) {  // FBoxSphereBounds {Origin, BoxExtent, SphereRadius}
        const uint32_t b = c + g_off.bounds.offset;
        sk.bounds[0] = F32(b), sk.bounds[1] = F32(b + 4), sk.bounds[2] = F32(b + 8), sk.bounds[3] = F32(b + 24);
      } else {
        sk.bounds[0] = sk.bounds[1] = sk.bounds[2] = 0, sk.bounds[3] = 1e30f;  // never culled
      }
      sk.env = lc.env_path;
      sk.mat_offset = uint32_t(out.materials.size());
      sk.mat_count = uint32_t(lc.materials.size());
      out.materials.insert(out.materials.end(), lc.materials.begin(), lc.materials.end());
      continue;
    }
    if (st.decals_on) NoteInstance(st, c, uint32_t(out.instances.size()));
    HybridScene::Instance& inst = out.instances.emplace_back();
    for (int i = 0; i < 16; ++i) inst.transform[i] = F32(c + g_off.local_to_world.offset + 4 * i);
    inst.mesh = lc.mesh_path;
    inst.light = lc.light_path;
    inst.env = lc.env_path;
    inst.scene_info = scene_info;
    inst.casts_dynamic_shadow = casts_dynamic_shadow;
    read_sky(inst.sky);
    if (g_off.motion_blur_scale.ok()) inst.motion_blur_scale = F32(c + g_off.motion_blur_scale.offset);
    static const auto channels = FindEx(U32(c + 0x34), "LightingChannels");
    static const auto initialized = Member(channels, "bInitialized");
    inst.light_channels = LightingChannels(c, channels, initialized);
    inst.sun_excluded = !SunReachesBounds(st, c) || SunIsIrrelevant(st, c);
    inst.occluder = GodRayOccluder(c);
    inst.mat_offset = uint32_t(out.materials.size());
    inst.mat_count = uint32_t(lc.materials.size());
    out.materials.insert(out.materials.end(), lc.materials.begin(), lc.materials.end());
  }
  out.walked = uint32_t(st.prims.size());
  out.live_materials.clear();
  for (MicWatch* w : g_mic_active) {  // live material
    RefreshMicWatch(*w);
    if (w->variant && !w->dead) out.live_materials.push_back({w->base, w->variant});
  }
  lap(g_prof.loop);
  out.decals.clear();
  out.decal_receivers.clear();
  if (st.decals_on && !kill_cull) LiveDecals(st, out);
  lap(g_prof.decals);
  g_prof.instances += out.instances.size(), g_prof.decal_count += st.decals.size(), g_prof.receivers += out.decal_receivers.size();
  // SpeedTree placements (B-187): the component's LocalToWorld (scale + translation), its tree asset and the actor's
  // rotation, which UE3 keeps out of the component transform for SpeedTree.
  out.trees.clear();
  for (const Primitive& p : st.tree_prims) {
    const uint32_t c = p.component;
    bool hidden = g_off.hidden_game.ok() && (U32(c + g_off.hidden_game.offset) & g_off.hidden_game.mask);
    const uint32_t owner = g_off.owner.ok() ? U32(c + g_off.owner.offset) : 0;
    if (Readable(owner)) {
      if (!g_off.actor) {
        g_off.actor = true;
        g_off.actor_hidden = FindProp(U32(owner + 0x34), "bHidden");
      }
      if (g_off.actor_hidden.ok()) hidden |= (U32(owner + g_off.actor_hidden.offset) & g_off.actor_hidden.mask) != 0;
    }
    if (hidden || kill_culled(c)) continue;
    static PropSite tree_site;
    const uint32_t tree = PropU32(tree_site, c, "SpeedTree");
    if (!Readable(tree)) continue;
    LiveTree& lt = st.trees[c];
    if (lt.tree != tree || !lt.component_path) {
      lt.tree = tree;
      lt.component_path = Intern(Path(c));
      lt.asset_path = Intern(Path(tree));
    }
    if (!lt.component_path || !lt.asset_path) continue;
    HybridScene::Tree& t = out.trees.emplace_back();
    for (int i = 0; i < 16; ++i) t.transform[i] = F32(c + g_off.local_to_world.offset + 4 * i);
    t.component = lt.component_path;
    t.asset = lt.asset_path;
    t.rotation[0] = t.rotation[1] = t.rotation[2] = 0;
    if (Readable(owner)) {
      static PropSite rotation_site;
      const Field rot = Prop(rotation_site, owner, "Rotation");
      if (rot.ok())
        for (int i = 0; i < 3; ++i) t.rotation[i] = int32_t(U32(owner + rot.offset + 4 * i));
    }
  }
  lap(g_prof.trees);
  out.emitters.clear();
  out.particle_rows.clear();
  out.particles_ms = 0;
  if (st.particles && !st.particle_prims.empty()) {
    const auto tp = std::chrono::steady_clock::now();
    std::vector<Primitive> all_particles;
    if (kill_cull) {  // B-345: the kill's view draws its own particle systems only
      all_particles = st.particle_prims;
      std::erase_if(st.particle_prims, [&](const Primitive& p) { return kill_culled(p.component); });
    }
    LiveParticles(st, out, cam, hs->max_draw.load(std::memory_order_relaxed) != 0);
    if (kill_cull) st.particle_prims = std::move(all_particles);
    out.particles_ms = float(Ms(tp, std::chrono::steady_clock::now()));
  }
  // Lights, fog and post for n1 (properties read live; the component list comes from the last walk). Binary records
  // (B-188) unless BOTS_N1_FEED=json; both with BOTS_N1_FEED_VERIFY=1.
  lap(g_prof.particles);
  out.lighting.clear();
  out.lighting_ms = lights_ms;
  out.light_pending = false;
  if (feed_lighting) {
    const auto tl = std::chrono::steady_clock::now();
    if (st.json_feed || st.verify_feed) {
      out.lighting = "{\"v\":1";
      LightsPostJson(out.lighting, world_info, true, feed_fog_post);
      out.lighting += '}';
    }
    if (!st.json_feed) {
      HybridLighting& nl = st.next_light;
      bool post_changed = false;
      if (feed_fog_post) {
        if (std::getenv("BOTS_N1_FOGLOG")) {  // B-297: every attached fog component and its properties, as JSON
          static uint32_t n = 0;
          if (n++ % 4 == 0)
            for (uint32_t f : g_extras.fog) {
              if (!IsObject(f)) continue;
              std::string js;
              ObjectJson(js, f, "ActorComponent");
              REXLOG_INFO("scenefeed fog component {:08X} {}: {}", f, Path(f), js);
              static std::unordered_set<uint32_t> seen_fog;
              if (seen_fog.insert(f).second) {  // once per volume: the owner actor and the actors the volume lists
                LogActorPrimitives(U32(f + 0x28));
                const uint32_t arr = PropRecord(f, "FogVolumeActors");
                if (arr) {
                  const uint32_t at = f + U32(arr + 0x64);
                  const uint32_t d = U32(at), cnt = U32(at + 4);
                  for (uint32_t k = 0; Readable(d) && k < cnt && k < 16; ++k) LogActorPrimitives(U32(d + 4 * k));
                }
              }
            }
        }
        FogBin(nl.fog);
        PostBin(nl);
        if (PostMatsOn()) st.post_quick = PostQuick();
        post_changed = st.verify_feed || !st.have_fog_post || std::memcmp(&nl.fog, &st.last_fog, sizeof(HybridFog)) || nl.fogvols != st.last_fogvols ||
                       std::memcmp(&nl.post, &st.last_post, sizeof(HybridPost)) || nl.post_materials != st.last_materials ||
                       nl.post_params != st.last_params;
      }
      if (st.verify_feed || !SameLights(nl, st.last_light) || post_changed) {
        nl.has_fog_post = post_changed;
        if (post_changed)
          st.last_fogvols = nl.fogvols, st.last_fog = nl.fog, st.last_post = nl.post, st.last_materials = nl.post_materials, st.last_params = nl.post_params;
        st.have_fog_post |= post_changed;
        st.last_light.lights = nl.lights, st.last_light.sh = nl.sh, st.last_light.paths = nl.paths;
        st.last_light.light_guids = nl.light_guids;
        st.last_light.light_channels = nl.light_channels;
        out.light = nl;
        out.light_pending = true;
      }
    }
    out.lighting_ms += float(Ms(tl, std::chrono::steady_clock::now()));
  }
  lap(g_prof.lighting);
  out.frame = ++st.frame;
  out.cam_seq = hs->published.load(std::memory_order_acquire);
  if (N1ViewLogOn() && N1ViewLogGate(0x3002, (out.instances.empty() ? 1 : 0) + (out.skeletal.empty() ? 2 : 0)))
    REXLOG_INFO("viewlog: live scene frame {} cam_seq {} instances {} skeletal {} emitters {}", out.frame, out.cam_seq,
                out.instances.size(), out.skeletal.size(), out.emitters.size());
  out.build_ms = float(Ms(t0, std::chrono::steady_clock::now()));
  if (g_prof.on) g_prof.total += out.build_ms, g_prof.Report();
  std::lock_guard lock(hs->scene_mutex);
  // Keep a lighting update the renderer has not taken yet when this frame brings none, and fold an unconsumed fog and
  // post update into a newer lights-only one.
  if (out.lighting.empty() && !hs->scene.lighting.empty()) std::swap(out.lighting, hs->scene.lighting);
  if (hs->scene.light_pending) {
    if (!out.light_pending) {
      std::swap(out.light, hs->scene.light);
      out.light_pending = true;
    } else if (hs->scene.light.has_fog_post && !out.light.has_fog_post && !st.verify_feed) {  // (verify: JSON is not merged)
      out.light.has_fog_post = true;
      out.light.fog = hs->scene.light.fog, out.light.post = hs->scene.light.post;
      out.light.post_materials = hs->scene.light.post_materials;
      out.light.post_params = hs->scene.light.post_params;
      out.light.fogvols = hs->scene.light.fogvols;
    }
  }
  std::swap(hs->scene, out);
  hs->scene_cv.notify_all();
}

}  // namespace bots::scenefeed

// FScene's add functions (this build; FScene vtable at 0x82096920, found from the render commands each one enqueues,
// whose DescribeCommand returns the names below). Each is called on the game thread with the component as r4; the
// hook calls the original and then records the component for Track(). Nothing in the game's behaviour changes.
//   sub_827834D0  FScene::AddPrimitive(UPrimitiveComponent*)        FAddPrimitiveCommand
//   sub_827836F8  FScene::AddLight(ULightComponent*)                FAddLightCommand
//   sub_8277D9D0  FScene::AddHeightFog(UHeightFogComponent*)        FAddFogCommand
//   sub_82783918  FScene::AddFogVolume(UFogVolumeDensityComponent*, UPrimitiveComponent*)   FAddFogVolumeCommand
extern "C" {
void __imp__sub_827834D0(PPCContext& __restrict ctx, uint8_t* base);
void __imp__sub_827836F8(PPCContext& __restrict ctx, uint8_t* base);
void __imp__sub_8277D9D0(PPCContext& __restrict ctx, uint8_t* base);
void __imp__sub_82783918(PPCContext& __restrict ctx, uint8_t* base);
}
namespace {
// The component's UObject Index is read here, while it is certainly live; Track checks the table slot against it
// before reading the component again (it may be freed by then).
void Added(uint8_t* base, uint32_t component) {
  if (!bots::scenefeed::Readable(component)) return;
  uint32_t index;
  std::memcpy(&index, base + component + 0x04, 4);
  index = __builtin_bswap32(index);
  std::lock_guard lock(bots::scenefeed::g_added_mutex);
  if (bots::scenefeed::g_added.size() < (1u << 20))
    // Before the feed's first frame g_base is not set yet; nothing is tracked then, and the first frame's full walk
    // finds everything.
    bots::scenefeed::g_added.push_back(
        {component, bots::scenefeed::g_base && bots::scenefeed::Readable(component) ? bots::scenefeed::U32(component + 4)
                                                                                    : ~0u});
}
}  // namespace
#define BOTS_SCENE_ADD_HOOK(addr)                                       \
  extern "C" void sub_##addr(PPCContext& __restrict ctx, uint8_t* base) { \
    const uint32_t component = ctx.r4.u32;                              \
    __imp__sub_##addr(ctx, base);                                       \
    Added(base, component);                                             \
  }
BOTS_SCENE_ADD_HOOK(827834D0)
BOTS_SCENE_ADD_HOOK(827836F8)
BOTS_SCENE_ADD_HOOK(8277D9D0)
BOTS_SCENE_ADD_HOOK(82783918)
#undef BOTS_SCENE_ADD_HOOK
