// Which Vulkan layers will load into the game (the "summary: vulkan layers:" line, the diagnostics file's "Vulkan layers"
// section and the crash header line). Third-party layers (frame generation, overlays, capture tools) are loaded by the
// Vulkan loader into every Vulkan program, and a crash inside one looks like a crash in the game with nothing in our log.
//
// This header is the pure part (manifest parsing, the loader's enable/disable rules, formatting) with no SDK or OS
// dependencies: tests/vk_layers_test.cpp builds it alone. Finding the manifests and asking the loader is src/vk_layers.cpp.
//
// The rules follow the loader's layer documentation. An implicit layer from an implicit_layer.d manifest loads unless its
// "disable_environment" variable is set, and (when the manifest has an "enable_environment") only when that variable is
// set. An explicit layer loads only when VK_INSTANCE_LAYERS or VK_LOADER_LAYERS_ENABLE names it. VK_LOADER_LAYERS_DISABLE
// turns layers off. Only variable names are ever reported, never values.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bots::vk {

struct Layer {
  std::string name;
  std::string api_version;    // "1.3.0" (the manifest's api_version, or the loader's spec version)
  std::string impl_version;   // the manifest's implementation_version ("1")
  std::string description;
  std::string file;           // the manifest's file name only, no folder (empty when only the loader knows it)
  bool implicit = false;      // from implicit_layer.d (or the registry's ImplicitLayers)
  bool from_loader = false;   // known only from vkEnumerateInstanceLayerProperties (source not classified)
  std::string enable_env;     // implicit layers: the variable that turns it on, if the manifest has one
  std::string disable_env;    // implicit layers: the variable that turns it off
  bool registry_off = false;  // Windows: the registry value is nonzero, which the loader treats as "do not load"
  // Decided by Decide():
  bool active = false;
  std::string why;            // "implicit", "implicit (driver)", "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", or for
                              // a layer that will not load, "off: <VARIABLE> is set" / "off: explicit layer"
};

// ---- A small JSON reader (layer manifests are small; this needs no library). ----
struct Json {
  enum Type { kNull, kString, kNumber, kBool, kObject, kArray } type = kNull;
  std::string str;  // string value, or the number's text
  std::vector<std::string> keys;  // object member names (parallel to items; a vector of an incomplete type is fine, a pair isn't)
  std::vector<Json> items;        // object member values, or array items
  const Json* Find(std::string_view key) const {
    for (size_t i = 0; i < keys.size() && i < items.size(); ++i)
      if (keys[i] == key) return &items[i];
    return nullptr;
  }
};

namespace detail {

struct Reader {
  std::string_view s;
  size_t i = 0;
  bool ok = true;
  void Ws() {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  }
  bool Str(std::string& out) {
    if (i >= s.size() || s[i] != '"') return ok = false;
    ++i;
    out.clear();
    while (i < s.size() && s[i] != '"') {
      char c = s[i++];
      if (c == '\\' && i < s.size()) {
        const char e = s[i++];
        switch (e) {
          case 'n': c = '\n'; break;
          case 't': c = '\t'; break;
          case 'r': c = '\r'; break;
          case 'b': c = '\b'; break;
          case 'f': c = '\f'; break;
          case 'u':
            i = std::min(s.size(), i + 4);
            c = '?';
            break;
          default: c = e; break;  // \" \\ \/
        }
      }
      out += c;
    }
    if (i >= s.size()) return ok = false;
    ++i;
    return true;
  }
  Json Value(int depth) {
    Json j;
    Ws();
    if (!ok || i >= s.size() || depth > 24) {
      ok = false;
      return j;
    }
    const char c = s[i];
    if (c == '"') {
      j.type = Json::kString;
      Str(j.str);
    } else if (c == '{') {
      j.type = Json::kObject;
      ++i;
      Ws();
      if (i < s.size() && s[i] == '}') {
        ++i;
        return j;
      }
      while (ok) {
        Ws();
        std::string key;
        if (!Str(key)) break;
        Ws();
        if (i >= s.size() || s[i] != ':') {
          ok = false;
          break;
        }
        ++i;
        Json v = Value(depth + 1);
        j.keys.push_back(std::move(key));
        j.items.push_back(std::move(v));
        Ws();
        if (i < s.size() && s[i] == ',') {
          ++i;
          continue;
        }
        if (i < s.size() && s[i] == '}') {
          ++i;
          break;
        }
        ok = false;
      }
    } else if (c == '[') {
      j.type = Json::kArray;
      ++i;
      Ws();
      if (i < s.size() && s[i] == ']') {
        ++i;
        return j;
      }
      while (ok) {
        j.items.push_back(Value(depth + 1));
        Ws();
        if (i < s.size() && s[i] == ',') {
          ++i;
          continue;
        }
        if (i < s.size() && s[i] == ']') {
          ++i;
          break;
        }
        ok = false;
      }
    } else {
      const size_t start = i;
      while (i < s.size() && !std::strchr(",]} \t\r\n", s[i])) ++i;
      j.str = std::string(s.substr(start, i - start));
      if (j.str == "true" || j.str == "false") j.type = Json::kBool;
      else if (j.str == "null") j.type = Json::kNull;
      else if (!j.str.empty() && (std::isdigit(static_cast<unsigned char>(j.str[0])) || j.str[0] == '-')) j.type = Json::kNumber;
      else ok = false;
    }
    return j;
  }
};

// The text with control characters turned into spaces and a length limit, for names and descriptions out of files we
// don't control.
inline std::string Clean(std::string_view v, size_t max) {
  std::string r;
  for (char c : v) {
    if (r.size() >= max) {
      r += "...";
      break;
    }
    r += (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) ? ' ' : c;
  }
  return r;
}

inline std::string StringOf(const Json* j) { return (j && (j->type == Json::kString || j->type == Json::kNumber)) ? j->str : ""; }

// The first member's name of an environment object ({"NAME": "1"}), the variable the loader looks at.
inline std::string FirstKey(const Json* j) { return (j && j->type == Json::kObject && !j->keys.empty()) ? j->keys[0] : std::string(); }

}  // namespace detail

inline bool ParseJson(std::string_view text, Json& out) {
  detail::Reader r{text};
  out = r.Value(0);
  return r.ok && out.type == Json::kObject;
}

// The layers one manifest file describes (the "layer" object, or each entry of "layers"). `file` is the manifest's file
// name (any folder is dropped). Returns nothing for text that isn't a layer manifest.
inline std::vector<Layer> ParseManifest(std::string_view text, std::string_view file, bool implicit) {
  std::vector<Layer> out;
  Json root;
  if (!ParseJson(text, root)) return out;
  std::vector<const Json*> objs;
  if (const Json* l = root.Find("layer"); l && l->type == Json::kObject) objs.push_back(l);
  if (const Json* ls = root.Find("layers"); ls && ls->type == Json::kArray)
    for (const Json& j : ls->items)
      if (j.type == Json::kObject) objs.push_back(&j);
  size_t slash = file.find_last_of("/\\");
  const std::string base(slash == std::string_view::npos ? file : file.substr(slash + 1));
  for (const Json* o : objs) {
    Layer l;
    l.name = detail::Clean(detail::StringOf(o->Find("name")), 120);
    if (l.name.empty()) continue;
    l.api_version = detail::Clean(detail::StringOf(o->Find("api_version")), 24);
    l.impl_version = detail::Clean(detail::StringOf(o->Find("implementation_version")), 24);
    l.description = detail::Clean(detail::StringOf(o->Find("description")), 160);
    l.file = detail::Clean(base, 80);
    l.implicit = implicit;
    l.enable_env = detail::Clean(detail::FirstKey(o->Find("enable_environment")), 80);
    l.disable_env = detail::Clean(detail::FirstKey(o->Find("disable_environment")), 80);
    out.push_back(std::move(l));
  }
  return out;
}

using GetEnv = std::function<std::string(const char*)>;

// Split a list from an environment variable on , : ; (names only, so a path separator can't confuse it).
inline std::vector<std::string> SplitNames(std::string_view v) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : v) {
    if (c == ',' || c == ':' || c == ';') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else if (!std::isspace(static_cast<unsigned char>(c))) {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

// `*` matches any run of characters; everything else matches itself (the loader's filter globs).
inline bool GlobMatch(std::string_view pat, std::string_view s) {
  size_t p = 0, i = 0, star = std::string_view::npos, mark = 0;
  while (i < s.size()) {
    if (p < pat.size() && pat[p] == '*') {
      star = p++;
      mark = i;
    } else if (p < pat.size() && pat[p] == s[i]) {
      ++p;
      ++i;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      i = ++mark;
    } else {
      return false;
    }
  }
  while (p < pat.size() && pat[p] == '*') ++p;
  return p == pat.size();
}

// Whether a VK_LOADER_LAYERS_ENABLE / _DISABLE list names the layer: a glob on the name, or ~all~, ~implicit~, ~explicit~.
inline bool FilterMatches(const std::vector<std::string>& filters, const Layer& l) {
  for (const std::string& f : filters) {
    if (f == "~all~" || (f == "~implicit~" && l.implicit) || (f == "~explicit~" && !l.implicit) || GlobMatch(f, l.name)) return true;
  }
  return false;
}

// The variables (names only) that change which layers load and are set in this environment.
inline std::vector<std::string> LayerEnvInEffect(const GetEnv& env) {
  std::vector<std::string> out;
  for (const char* n : {"VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_DISABLE", "VK_LOADER_LAYERS_ALLOW",
                        "VK_LAYER_PATH", "VK_ADD_LAYER_PATH", "VK_ADD_IMPLICIT_LAYER_PATH", "VK_LOADER_DISABLE_INST_EXT_FILTER",
                        "VK_LOADER_DRIVERS_SELECT", "VK_LOADER_DRIVERS_DISABLE", "VK_DRIVER_FILES", "VK_ICD_FILENAMES"})
    if (!env(n).empty()) out.emplace_back(n);
  return out;
}

// Decides whether the loader will load the layer in this environment; fills active and why.
inline void Decide(Layer& l, const GetEnv& env) {
  const auto disable = SplitNames(env("VK_LOADER_LAYERS_DISABLE"));
  const auto enable = SplitNames(env("VK_LOADER_LAYERS_ENABLE"));
  const auto instance_layers = SplitNames(env("VK_INSTANCE_LAYERS"));
  l.active = false;
  if (FilterMatches(disable, l)) {
    l.why = "off: VK_LOADER_LAYERS_DISABLE";
    return;
  }
  bool listed = false;
  for (const std::string& n : instance_layers) listed = listed || n == l.name;
  if (l.implicit) {
    if (l.registry_off) {
      l.why = "off: the registry entry is set to 1";
      return;
    }
    if (FilterMatches(enable, l)) {
      l.active = true;
      l.why = "VK_LOADER_LAYERS_ENABLE";
      return;
    }
    if (!l.disable_env.empty() && !env(l.disable_env.c_str()).empty()) {
      l.why = "off: " + l.disable_env + " is set";
      return;
    }
    if (!l.enable_env.empty() && env(l.enable_env.c_str()).empty()) {
      l.why = "off: " + l.enable_env + " is not set";
      return;
    }
    l.active = true;
    l.why = l.from_loader ? "implicit (driver)" : "implicit";
    return;
  }
  if (listed) {
    l.active = true;
    l.why = "VK_INSTANCE_LAYERS";
  } else if (FilterMatches(enable, l)) {
    l.active = true;
    l.why = "VK_LOADER_LAYERS_ENABLE";
  } else {
    l.why = "off: explicit layer, not requested";
  }
}

// "VK_LAYER_X (api 1.3.0, impl 1)". Version parts that are unknown are left out.
inline std::string LayerLabel(const Layer& l) {
  std::string v;
  if (!l.api_version.empty()) v += "api " + l.api_version;
  if (!l.impl_version.empty()) v += std::string(v.empty() ? "" : ", ") + "impl " + l.impl_version;
  return l.name + (v.empty() ? "" : " (" + v + ")");
}

// "summary: vulkan layers: A (api 1.3.0, impl 1), B (...)", or "none" when nothing will load. One line, no newline. Only
// layers that will load are listed, in a stable order (by name).
inline std::string SummaryText(std::vector<Layer> layers) {
  std::vector<std::string> names;
  std::vector<const Layer*> act;
  for (const Layer& l : layers)
    if (l.active) act.push_back(&l);
  std::stable_sort(act.begin(), act.end(), [](const Layer* a, const Layer* b) { return a->name < b->name; });
  std::string list;
  for (size_t i = 0; i < act.size(); ++i) list += (i ? ", " : "") + LayerLabel(*act[i]);
  return list.empty() ? "none" : list;
}

// The diagnostics file's "Vulkan layers" section: one block per layer that will load (its source and manifest file name,
// the description), the layers found but not loading with the reason, and the variables in effect (names only).
inline std::string DetailText(const std::vector<Layer>& layers, const std::vector<std::string>& env_names, const std::string& loader_note) {
  std::string out;
  bool any = false;
  for (const Layer& l : layers) {
    if (!l.active) continue;
    any = true;
    out += "loads: " + LayerLabel(l) + "\n";
    out += "  why: " + l.why + (l.implicit ? "" : " (explicit layer)") + "\n";
    if (!l.file.empty()) out += "  manifest: " + l.file + "\n";
    if (!l.description.empty()) out += "  description: " + l.description + "\n";
  }
  if (!any) out += "no layer will load\n";
  std::string off;
  for (const Layer& l : layers) {
    if (l.active) continue;
    // Explicit layers that nobody asked for are the normal case (a validation layer installed on the system); only the
    // implicit ones switched off are worth a line.
    if (!l.implicit) continue;
    off += "  " + l.name + ": " + l.why + (l.file.empty() ? "" : " [" + l.file + "]") + "\n";
  }
  if (!off.empty()) out += "implicit layers found but not loading:\n" + off;
  size_t explicit_off = 0;
  for (const Layer& l : layers) explicit_off += (!l.active && !l.implicit) ? 1 : 0;
  if (explicit_off) out += std::to_string(explicit_off) + " explicit layer(s) installed but not requested\n";
  if (!env_names.empty()) {
    out += "variables set that affect layers (values not logged):";
    for (const std::string& n : env_names) out += " " + n;
    out += "\n";
  }
  if (!loader_note.empty()) out += loader_note + "\n";
  return out;
}

// Everything Detect() found.
struct Report {
  std::vector<Layer> layers;
  std::vector<std::string> env_names;
  std::string loader_note;
  std::string line;    // the text after "summary: vulkan layers: "
  std::string detail;  // the diagnostics file's section body
};

// Reads the manifests and asks the loader (src/vk_layers.cpp). Safe to call from any thread, once at startup.
Report Detect();

}  // namespace bots::vk
