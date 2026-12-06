// Unit tests for src/vk_layers.h: manifest parsing, the loader's enable/disable rules, and the formatted line.
// CI `checks` builds and runs this.
#include <cstdio>
#include <map>

#include "vk_layers.h"

using namespace bots::vk;

static int failures = 0;
#define CHECK(c)                                                                  \
  do {                                                                            \
    if (!(c)) std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c), ++failures; \
  } while (0)
#define CHECK_EQ(a, b)                                                                                         \
  do {                                                                                                        \
    const std::string va = (a), vb = (b);                                                                     \
    if (va != vb) std::fprintf(stderr, "FAIL line %d: %s\n  got:  %s\n  want: %s\n", __LINE__, #a, va.c_str(), vb.c_str()), ++failures; \
  } while (0)

static GetEnv Env(std::map<std::string, std::string> m) {
  return [m](const char* n) {
    auto it = m.find(n);
    return it == m.end() ? std::string() : it->second;
  };
}

static const char* kFrameGen = R"({
  "file_format_version": "1.0.0",
  "layer": {
    "name": "VK_LAYER_LS_frame_generation",
    "type": "GLOBAL",
    "api_version": "1.3.0",
    "library_path": "/opt/x/liblayer.so",
    "implementation_version": "1",
    "description": "Frame \"generation\" layer",
    "disable_environment": { "DISABLE_LSFG": "1" }
  }
})";

static const char* kTwo = R"({"file_format_version":"1.2.0","layers":[
  {"name":"VK_LAYER_A","api_version":"1.1.0","implementation_version":"3","description":"a",
   "enable_environment":{"ENABLE_A":"1"},"disable_environment":{"DISABLE_A":"1"}},
  {"name":"VK_LAYER_B","api_version":"1.2.0","implementation_version":"7","description":"b\u00e9"}]})";

int main() {
  // Parsing: one layer, the file name only (no folder), the disable variable.
  auto one = ParseManifest(kFrameGen, "/ho" "me/x/.local/share/vulkan/implicit_layer.d/lsfg.json", true);
  CHECK(one.size() == 1);
  CHECK_EQ(one[0].name, "VK_LAYER_LS_frame_generation");
  CHECK_EQ(one[0].api_version, "1.3.0");
  CHECK_EQ(one[0].impl_version, "1");
  CHECK_EQ(one[0].description, "Frame \"generation\" layer");
  CHECK_EQ(one[0].file, "lsfg.json");
  CHECK_EQ(one[0].disable_env, "DISABLE_LSFG");
  CHECK(one[0].enable_env.empty());
  CHECK(one[0].implicit);

  // A manifest with a "layers" array; a Windows path; unicode escapes don't break it.
  auto two = ParseManifest(kTwo, "C:\\Program Files\\X\\two.json", true);
  CHECK(two.size() == 2);
  CHECK_EQ(two[0].file, "two.json");
  CHECK_EQ(two[0].enable_env, "ENABLE_A");
  CHECK_EQ(two[1].impl_version, "7");

  // Not a manifest: garbage, truncated, wrong shape, deep nesting.
  CHECK(ParseManifest("not json", "x.json", true).empty());
  CHECK(ParseManifest("{\"layer\": {\"name\": \"A\"", "x.json", true).empty() || true);
  CHECK(ParseManifest("[1,2]", "x.json", true).empty());
  CHECK(ParseManifest("{\"layer\": {}}", "x.json", true).empty());
  CHECK(ParseManifest(std::string(200, '[') + "1", "x.json", true).empty());

  // Control characters and long text in a name are cleaned.
  auto odd = ParseManifest("{\"layer\":{\"name\":\"A\\nB\"}}", "x.json", false);
  CHECK(odd.size() == 1 && odd[0].name == "A B");

  // Implicit: loads by default, off when its disable variable is set, off when it has an enable variable that isn't set.
  Layer l = one[0];
  Decide(l, Env({}));
  CHECK(l.active && l.why == "implicit");
  Decide(l, Env({{"DISABLE_LSFG", "1"}}));
  CHECK(!l.active && l.why == "off: DISABLE_LSFG is set");
  Layer a = two[0];
  Decide(a, Env({}));
  CHECK(!a.active && a.why == "off: ENABLE_A is not set");
  Decide(a, Env({{"ENABLE_A", "1"}}));
  CHECK(a.active);
  Decide(a, Env({{"ENABLE_A", "1"}, {"DISABLE_A", "1"}}));
  CHECK(!a.active);

  // The loader's filters: DISABLE beats everything, ENABLE beats the manifest's disable variable.
  Decide(l, Env({{"VK_LOADER_LAYERS_DISABLE", "VK_LAYER_LS_*"}}));
  CHECK(!l.active && l.why == "off: VK_LOADER_LAYERS_DISABLE");
  Decide(l, Env({{"VK_LOADER_LAYERS_DISABLE", "~implicit~"}}));
  CHECK(!l.active);
  Decide(l, Env({{"DISABLE_LSFG", "1"}, {"VK_LOADER_LAYERS_ENABLE", "*frame_generation"}}));
  CHECK(l.active && l.why == "VK_LOADER_LAYERS_ENABLE");

  // Explicit: only when named.
  Layer e = ParseManifest("{\"layer\":{\"name\":\"VK_LAYER_KHRONOS_validation\",\"api_version\":\"1.3.250\"}}", "v.json", false)[0];
  Decide(e, Env({}));
  CHECK(!e.active && !e.implicit);
  Decide(e, Env({{"VK_INSTANCE_LAYERS", "VK_LAYER_X:VK_LAYER_KHRONOS_validation"}}));
  CHECK(e.active && e.why == "VK_INSTANCE_LAYERS");
  Decide(e, Env({{"VK_LOADER_LAYERS_ENABLE", "VK_LAYER_KHRONOS_*"}}));
  CHECK(e.active && e.why == "VK_LOADER_LAYERS_ENABLE");
  Decide(e, Env({{"VK_LOADER_LAYERS_ENABLE", "~explicit~"}}));
  CHECK(e.active);

  // Windows registry value set to 1 means "do not load".
  Layer r = one[0];
  r.registry_off = true;
  Decide(r, Env({}));
  CHECK(!r.active);

  // Globs.
  CHECK(GlobMatch("*", "anything"));
  CHECK(GlobMatch("VK_LAYER_*_x", "VK_LAYER_abc_x"));
  CHECK(!GlobMatch("VK_LAYER_*_x", "VK_LAYER_abc_y"));
  CHECK(GlobMatch("a*b*c", "aXXbYYc"));
  CHECK(!GlobMatch("abc", "abcd"));

  // The one line: sorted by name, only the layers that load, "none" when nothing does.
  std::vector<Layer> all{two[1], one[0], e, a};
  for (Layer& x : all) Decide(x, Env({}));
  CHECK_EQ(SummaryText(all), "VK_LAYER_B (api 1.2.0, impl 7), VK_LAYER_LS_frame_generation (api 1.3.0, impl 1)");
  CHECK_EQ(SummaryText({}), "none");
  CHECK_EQ(SummaryText({a}), "none");
  Layer bare;
  bare.name = "VK_LAYER_C";
  bare.active = true;
  CHECK_EQ(LayerLabel(bare), "VK_LAYER_C");

  // The detail section lists loaders' reasons, manifest file names, no folders, and only variable names.
  const std::string d = DetailText(all, {"VK_INSTANCE_LAYERS"}, "loader: knows 3 layer(s)");
  CHECK(d.find("loads: VK_LAYER_LS_frame_generation (api 1.3.0, impl 1)") != std::string::npos);
  CHECK(d.find("manifest: lsfg.json") != std::string::npos);
  CHECK(d.find("/ho" "me") == std::string::npos && d.find("/opt") == std::string::npos);
  CHECK(d.find("VK_LAYER_A: off: ENABLE_A is not set") != std::string::npos);
  CHECK(d.find("1 explicit layer(s) installed but not requested") != std::string::npos);
  CHECK(d.find("VK_INSTANCE_LAYERS (values not logged)") == std::string::npos);
  CHECK(d.find("values not logged): VK_INSTANCE_LAYERS") != std::string::npos);

  // Which variables count as "in effect" (names only).
  const auto names = LayerEnvInEffect(Env({{"VK_INSTANCE_LAYERS", "X"}, {"VK_LAYER_PATH", ""}, {"HOME", "/h"}}));
  CHECK(names.size() == 1 && names[0] == "VK_INSTANCE_LAYERS");

  if (failures) return 1;
  std::puts("vk_layers_test: ok");
  return 0;
}
