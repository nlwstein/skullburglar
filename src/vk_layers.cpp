// Finds the Vulkan layers that will load (vk_layers.h has the rules): reads the loader's implicit and explicit layer
// manifests where the loader looks for them, asks the loader itself what it knows (vkEnumerateInstanceLayerProperties,
// which reads manifests but loads no layer library), and decides which will load in this environment.
#include "vk_layers.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace bots::vk {
namespace {

namespace fs = std::filesystem;

std::string Env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

std::vector<std::string> SplitPaths(const std::string& v) {
  std::vector<std::string> out;
  std::string cur;
#if defined(_WIN32)
  const char sep = ';';
#else
  const char sep = ':';
#endif
  for (char c : v) {
    if (c == sep) {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string ReadSmall(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::string s(1 << 20, '\0');
  f.read(s.data(), std::streamsize(s.size()));
  s.resize(size_t(f.gcount()));
  return s;
}

void ScanDir(const fs::path& dir, bool implicit, std::vector<Layer>& out) {
  std::error_code ec;
  std::vector<fs::path> files;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    if (it->path().extension() == ".json") files.push_back(it->path());
  std::sort(files.begin(), files.end());
  for (const fs::path& f : files)
    for (Layer& l : ParseManifest(ReadSmall(f), f.filename().string(), implicit)) out.push_back(std::move(l));
}

#if defined(_WIN32)
// HKLM and HKCU SOFTWARE\Khronos\Vulkan\<Implicit|Explicit>Layers: each value NAME is a manifest path, DWORD 0 = enabled.
void ScanRegistry(bool implicit, std::vector<Layer>& out) {
  const char* sub = implicit ? "SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers" : "SOFTWARE\\Khronos\\Vulkan\\ExplicitLayers";
  for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
    HKEY key = nullptr;
    if (RegOpenKeyExA(root, sub, 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) continue;
    for (DWORD i = 0;; ++i) {
      char name[4096];
      DWORD nlen = sizeof(name), type = 0, data = 0, dlen = sizeof(data);
      const LONG r = RegEnumValueA(key, i, name, &nlen, nullptr, &type, reinterpret_cast<BYTE*>(&data), &dlen);
      if (r == ERROR_NO_MORE_ITEMS) break;
      if (r != ERROR_SUCCESS || type != REG_DWORD) continue;
      const fs::path manifest(std::string(name, nlen));
      for (Layer& l : ParseManifest(ReadSmall(manifest), manifest.filename().string(), implicit)) {
        l.registry_off = data != 0;
        out.push_back(std::move(l));
      }
    }
    RegCloseKey(key);
  }
}
#else
std::vector<std::string> ManifestDirs(bool implicit) {
  const char* kind = implicit ? "vulkan/implicit_layer.d" : "vulkan/explicit_layer.d";
  const std::string home = Env("HOME");
  std::vector<std::string> bases;
  const std::string cfg = Env("XDG_CONFIG_HOME");
  bases.push_back(!cfg.empty() ? cfg : (home.empty() ? "" : home + "/.config"));
  for (const std::string& d : SplitPaths(Env("XDG_CONFIG_DIRS").empty() ? "/etc/xdg" : Env("XDG_CONFIG_DIRS"))) bases.push_back(d);
  for (const char* d : {"/etc", "/usr/local/etc"}) bases.push_back(d);
#if defined(__APPLE__)
  for (const char* d : {"/opt/homebrew/etc", "/opt/homebrew/share"}) bases.push_back(d);
#endif
  const std::string data = Env("XDG_DATA_HOME");
  bases.push_back(!data.empty() ? data : (home.empty() ? "" : home + "/.local/share"));
  for (const std::string& d : SplitPaths(Env("XDG_DATA_DIRS").empty() ? "/usr/local/share:/usr/share" : Env("XDG_DATA_DIRS")))
    bases.push_back(d);
  std::vector<std::string> dirs;
  for (const std::string& b : bases)
    if (!b.empty()) dirs.push_back(b + "/" + kind);
  if (implicit) {
    for (const std::string& d : SplitPaths(Env("VK_ADD_IMPLICIT_LAYER_PATH"))) dirs.push_back(d);
  } else {
    if (!Env("VK_LAYER_PATH").empty()) {  // replaces the standard folders for explicit layers
      dirs.clear();
      for (const std::string& d : SplitPaths(Env("VK_LAYER_PATH"))) dirs.push_back(d);
    }
    for (const std::string& d : SplitPaths(Env("VK_ADD_LAYER_PATH"))) dirs.push_back(d);
  }
  return dirs;
}
#endif

struct LoaderProps {  // VkLayerProperties
  char layerName[256];
  uint32_t specVersion;
  uint32_t implementationVersion;
  char description[256];
};

// What the loader knows, or false (with a note) when it isn't installed or answers an error.
bool AskLoader(std::vector<Layer>& out, std::string& note) {
  using Fn = int (*)(uint32_t*, LoaderProps*);
  Fn fn = nullptr;
#if defined(_WIN32)
  HMODULE m = LoadLibraryA("vulkan-1.dll");
  if (m) fn = reinterpret_cast<Fn>(GetProcAddress(m, "vkEnumerateInstanceLayerProperties"));
#else
  void* m = nullptr;
  for (const char* n : {"libvulkan.so.1", "libvulkan.1.dylib", "libvulkan.dylib"})
    if ((m = dlopen(n, RTLD_NOW | RTLD_LOCAL))) break;
  if (m) fn = reinterpret_cast<Fn>(dlsym(m, "vkEnumerateInstanceLayerProperties"));
#endif
  if (!fn) {
    note = "loader: not available to ask (no Vulkan loader library found)";
    return false;
  }
  uint32_t n = 0;
  if (fn(&n, nullptr) != 0) {
    note = "loader: vkEnumerateInstanceLayerProperties failed";
    return false;
  }
  std::vector<LoaderProps> props(n);
  if (n && fn(&n, props.data()) < 0) {
    note = "loader: vkEnumerateInstanceLayerProperties failed";
    return false;
  }
  props.resize(n);
  for (const LoaderProps& p : props) {
    Layer l;
    l.name = detail::Clean(std::string(p.layerName, strnlen(p.layerName, sizeof(p.layerName))), 120);
    l.api_version = std::to_string(p.specVersion >> 22) + "." + std::to_string((p.specVersion >> 12) & 0x3ff) + "." +
                    std::to_string(p.specVersion & 0xfff);
    l.impl_version = std::to_string(p.implementationVersion);
    l.description = detail::Clean(std::string(p.description, strnlen(p.description, sizeof(p.description))), 160);
    l.from_loader = true;
    out.push_back(std::move(l));
  }
  note = "loader: knows " + std::to_string(n) + " layer(s)";
  return true;
}

}  // namespace

Report Detect() {
  const GetEnv env = Env;
  std::vector<Layer> layers;
#if defined(_WIN32)
  ScanRegistry(true, layers);
  ScanRegistry(false, layers);
  for (const std::string& d : SplitPaths(Env("VK_ADD_IMPLICIT_LAYER_PATH"))) ScanDir(d, true, layers);
  for (const std::string& d : SplitPaths(Env("VK_LAYER_PATH"))) ScanDir(d, false, layers);
  for (const std::string& d : SplitPaths(Env("VK_ADD_LAYER_PATH"))) ScanDir(d, false, layers);
#else
  for (const std::string& d : ManifestDirs(true)) ScanDir(d, true, layers);
  for (const std::string& d : ManifestDirs(false)) ScanDir(d, false, layers);
#endif
  // The same layer can sit in two folders; the loader uses the first.
  std::set<std::string> seen;
  std::vector<Layer> unique;
  for (Layer& l : layers)
    if (seen.insert(l.name).second) unique.push_back(std::move(l));
  layers = std::move(unique);

  Report r;
  std::vector<Layer> known;
  AskLoader(known, r.loader_note);
  for (Layer& k : known) {
    bool have = false;
    for (Layer& l : layers) {
      if (l.name != k.name) continue;
      have = true;
      if (l.api_version.empty()) l.api_version = k.api_version;
      if (l.impl_version.empty()) l.impl_version = k.impl_version;
      if (l.description.empty()) l.description = k.description;
    }
#if defined(_WIN32)
    // On Windows a layer the loader reports that no manifest we read describes is almost always one the graphics
    // driver registers itself (implicit); mark it so it is listed. Elsewhere our folders are the loader's folders, so
    // it is an explicit layer from a folder we don't know and stays unlisted.
    if (!have) {
      k.implicit = true;
      layers.push_back(std::move(k));
    }
#else
    (void)have;
#endif
  }
  for (Layer& l : layers) Decide(l, env);
  r.env_names = LayerEnvInEffect(env);
  r.line = SummaryText(layers);
  r.detail = DetailText(layers, r.env_names, r.loader_note);
  r.layers = std::move(layers);
  return r;
}

}  // namespace bots::vk
