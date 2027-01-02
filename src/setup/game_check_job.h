// The launcher's running and last "Check the game files" (game_check.h): the worker thread, and the result in the log,
// which puts it in the diagnostics file (About & logs). UI thread only, apart from the worker itself.
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <rex/logging.h>

#include "game_check.h"
#include "game_manifest.h"

namespace bots::setup {

class GameCheckJob {
 public:
  ~GameCheckJob() { Stop(); }

  bool Running() const { return worker_.joinable(); }
  const CheckProgress* progress() const { return state_ ? &state_->progress : nullptr; }
  // The last finished result for the folder now in use; null when there is none.
  const CheckReport* report() const { return have_ ? &report_ : nullptr; }
  bool installed_now() const { return installed_now_; }  // it came from an install or copy, not the button

  void Start(const std::filesystem::path& game_dir) {
    Stop();
    have_ = false;
    state_ = std::make_shared<State>();
    REXLOG_INFO("setup: checking the game files in {}", bots::PathUtf8(game_dir));
    worker_ = std::thread([state = state_, dir = game_dir] {
      const auto start = std::chrono::steady_clock::now();
      state->report = ScanGameFiles(dir, kGameManifest, state->progress);
      state->report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      state->done.store(true);
    });
  }

  // What an install or copy wrote: judged at once, nothing is read again.
  void FromInstall(const FileFacts& facts, const XexIdentity& xex) {
    Stop();
    report_ = Evaluate(kGameManifest, facts, xex);
    have_ = true;
    installed_now_ = true;
    Log("after installing");
  }

  // Once per frame.
  void Poll() {
    if (!Running() || !state_->done.load()) return;
    worker_.join();
    const bool cancelled = state_->report.verdict == CheckVerdict::kCancelled;
    report_ = std::move(state_->report);
    have_ = true;
    installed_now_ = false;
    if (cancelled) REXLOG_INFO("setup: game files check cancelled");
    else Log("check");
  }

  void Cancel() {
    if (Running()) state_->progress.cancel = true;
  }

  // The folder changed or is being written to: the result no longer says anything.
  void Forget() {
    Stop();
    have_ = false;
  }

 private:
  struct State {
    CheckProgress progress;
    CheckReport report;
    std::atomic<bool> done{false};
  };

  void Stop() {
    if (!worker_.joinable()) return;
    state_->progress.cancel = true;
    worker_.join();
  }

  void Log(const char* what) const {
    const char* verdict = report_.verdict == CheckVerdict::kGood      ? "good"
                          : report_.verdict == CheckVerdict::kBad     ? "DAMAGED OR MISSING FILES"
                                                                      : "unknown disc version, not checked";
    REXLOG_INFO("setup: game files {}: {} ({} files listed, {} damaged, {} missing, {:.2f} GB read, {:.1f} s)", what,
                verdict, report_.files, report_.damaged.size(), report_.missing.size(), report_.bytes_read / 1e9,
                report_.seconds);
    for (const auto& n : report_.damaged) REXLOG_WARN("setup: game file damaged: {}", n);
    for (const auto& n : report_.missing) REXLOG_WARN("setup: game file missing: {}", n);
  }

  std::shared_ptr<State> state_;
  std::thread worker_;
  CheckReport report_;
  bool have_ = false;
  bool installed_now_ = false;
};

}  // namespace bots::setup
