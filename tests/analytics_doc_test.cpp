// ANALYTICS.md must describe what the update check really sends: the fields in its update-check-fields table, the
// kUpdateCheckFields list and the query keys UpdateCheckUrl builds must be the same set. Add a field to the address
// without adding it to the list and the table (or the reverse) and this fails.
// Run from the repository root: c++ -std=c++20 -Wall -Werror -I src tests/analytics_doc_test.cpp src/setup/update_logic.cpp src/setup/ed25519.cpp -o /tmp/t && /tmp/t
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "setup/update_logic.h"

using namespace bots::setup;

#define CHECK(c)                                                       \
  do {                                                                 \
    if (!(c)) {                                                        \
      std::printf("FAIL line %d: %s\n", __LINE__, #c);                 \
      std::exit(1);                                                    \
    }                                                                  \
  } while (0)

// The first-column `keys` of the table between the marker comments.
static std::vector<std::string> DocFields(const std::string& doc) {
  const size_t a = doc.find("<!-- update-check-fields -->"), b = doc.find("<!-- /update-check-fields -->");
  CHECK(a != std::string::npos && b != std::string::npos && a < b);
  std::vector<std::string> keys;
  size_t pos = doc.find('\n', a) + 1;
  while (pos < b) {
    size_t nl = doc.find('\n', pos);
    const std::string line = doc.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.rfind("| `", 0) != 0) continue;  // the header and separator rows have no backticks first
    const size_t end = line.find('`', 3);
    CHECK(end != std::string::npos);
    keys.push_back(line.substr(3, end - 3));
  }
  return keys;
}

// The keys of the query string UpdateCheckUrl builds when every value is given.
static std::vector<std::string> UrlFields() {
  const std::string url = UpdateCheckUrl("https://x.example/version.json", "1.0.0", "windows", "new");
  std::vector<std::string> keys;
  size_t pos = url.find('?');
  CHECK(pos != std::string::npos);
  while (pos != std::string::npos) {
    const size_t eq = url.find('=', pos + 1);
    CHECK(eq != std::string::npos);
    keys.push_back(url.substr(pos + 1, eq - pos - 1));
    pos = url.find('&', eq);
  }
  return keys;
}

int main() {
  std::ifstream f("ANALYTICS.md");
  CHECK(f.good());  // run from the repository root
  const std::string doc((std::istreambuf_iterator<char>(f)), {});

  const std::vector<std::string> listed(std::begin(kUpdateCheckFields), std::end(kUpdateCheckFields));
  CHECK(DocFields(doc) == listed);
  CHECK(UrlFields() == listed);
  CHECK(std::set<std::string>(listed.begin(), listed.end()).size() == listed.size());

  // The User-Agent the page names is the one the update check sends.
  CHECK(doc.find(std::string("`") + kUpdateUserAgent + "`") != std::string::npos);

  // The opt-out the page names is the setting the launcher really has.
  CHECK(doc.find("Check for new versions") != std::string::npos);
  CHECK(doc.find("check_updates") != std::string::npos);
  std::printf("analytics_doc_test: all passed\n");
  return 0;
}
