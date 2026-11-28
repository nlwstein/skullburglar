// ANALYTICS.md, the one place the project says what it records, as text the launcher can show. The game build
// compiles the file in (CMakeLists.txt writes analytics_text.cpp from it); tools/launcher_preview.cpp reads it from the
// repository instead. Either way the launcher, the repository and the website show the same words.
#pragma once

namespace bots::setup {

// The Markdown text of ANALYTICS.md, never null (empty if the build has none).
const char* AnalyticsMarkdown();

}  // namespace bots::setup
