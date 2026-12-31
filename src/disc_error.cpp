// See disc_error.h. The game's call is taken in game_hooks.cpp (sub_8332C1D0, the console library's
// XShowDirtyDiscErrorUI: the game calls it when a read fails, and it never returns).
#include <cstdlib>

#include <rex/logging.h>

#include "disc_error.h"

namespace bots::disc_error {

void Quit() {
  rex::FlushLogging();
  std::_Exit(1);
}

bool ShowAndWait() {
  {
    std::lock_guard lock(g_mutex);
    std::string packages;
    for (const std::string& p : g_packages) packages += (packages.empty() ? "" : ", ") + p;
    REXLOG_ERROR("disc error: the game couldn't read one of its files; last file opened: {}; last packages, newest first: {}",
                 g_last_file.empty() ? "none" : g_last_file, packages.empty() ? "none" : packages);
  }
  if (!g_wake) return false;
  if (!g_open.exchange(true)) g_wake();
  while (!g_closed.load()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  return true;
}

void StartTestHook() {
  const char* seconds = std::getenv("BOTS_TEST_DISC_ERROR");
  if (!seconds || !*seconds) return;
  std::thread([wait = std::atof(seconds)] {
    std::this_thread::sleep_for(std::chrono::duration<double>(wait));
    REXLOG_INFO("disc error: test hook");
    if (ShowAndWait()) Quit();
  }).detach();
}

}  // namespace bots::disc_error
