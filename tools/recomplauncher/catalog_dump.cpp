// Prints the launcher's settings list (src/setup/settings_catalog.cpp) as JSON for tools/recomplauncher/generate.py,
// which compiles and runs it. No SDK needed.
#include "setup/settings.h"

#include <cstdio>
#include <string>

namespace {

std::string Quote(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') out += '\\', out += c;
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out + "\"";
}

const char* PageName(bots::setup::LauncherPage page) {
  using P = bots::setup::LauncherPage;
  switch (page) {
    case P::kGraphics: return "Graphics";
    case P::kHdr: return "HDR";
    case P::kGame: return "Game";
    case P::kControls: return "Controls";
    case P::kCoop: return "Co-op";
    case P::kUpdates: return "Updates";
    case P::kAbout: return "Diagnostics";
    case P::kBindings: return "Key bindings";
    default: return "";  // the generator refuses it
  }
}

}  // namespace

int main() {
  const auto catalog = bots::setup::SettingsCatalog();
  std::printf("[");
  for (size_t i = 0; i < catalog.size(); ++i) {
    const auto& s = catalog[i];
    std::printf("%s\n{\"cvar\": %s, \"label\": %s, \"help\": %s, \"page\": %s, \"group\": %s, \"text\": %s, \"binding\": %s, "
                "\"min\": %g, \"max\": %g, \"step\": %g, \"choices\": [",
                i ? "," : "", Quote(s.cvar).c_str(), Quote(s.label).c_str(), Quote(s.help).c_str(),
                Quote(PageName(s.page)).c_str(), Quote(s.group).c_str(), s.text ? "true" : "false",
                s.binding ? "true" : "false", s.slider_min, s.slider_max, s.slider_step);
    for (size_t j = 0; j < s.choices.size(); ++j)
      std::printf("%s[%s, %s]", j ? ", " : "", Quote(s.choices[j].value).c_str(), Quote(s.choices[j].label).c_str());
    std::printf("]}");
  }
  std::printf("\n]\n");
}
