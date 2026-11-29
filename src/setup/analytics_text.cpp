// See analytics_text.h. The bytes come from ANALYTICS.md, written by CMakeLists.txt into analytics_text.cpp in the build
// folder (NUL-terminated).
#include "analytics_text.h"

extern const unsigned char kAnalyticsBytes[];

namespace bots::setup {

const char* AnalyticsMarkdown() { return reinterpret_cast<const char*>(kAnalyticsBytes); }

}  // namespace bots::setup
