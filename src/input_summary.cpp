// Gathers the "summary: input:" line (input_summary.h) from the live settings and logs it when it changes. Called from the
// game's input poll (game_hooks.cpp); works with either renderer and in the menus, so a report carries the aim setup of
// the run whatever happened to the picture.
#include "input_summary.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "diagnostics.h"

namespace bots::diag {
namespace {

// An environment override that is set to something (as the code that reads it does: unset or empty is no override).
bool EnvSet(const char* name, double& value) {
  const char* v = std::getenv(name);
  if (!v || !*v) return false;
  value = std::atof(v);
  return true;
}

std::atomic<bool> g_gyro_preset_saved{false};

InputApplied Gather() {
  using rex::cvar::GetFlagByName;
  using rex::cvar::Query;
  InputApplied i;
  i.aim_assist = Query<bool>("aim_assist");
  i.aim_toggle = Query<bool>("aim_toggle");
  i.weapon_kick_setting = Query<double>("weapon_kick");
  i.weapon_kick = i.weapon_kick_setting;
  if (double env = 0; EnvSet("BOTS_WEAPON_KICK", env) && env >= 0) i.weapon_kick_env = true, i.weapon_kick = env;  // game_hooks.cpp: kick_env >= 0 wins
  i.weapon_kick = std::clamp(i.weapon_kick, 0.0, 100.0);  // kick::Factor
  i.pad_prompts = GetFlagByName("pad_prompts");
  i.right_stick_deadzone = std::clamp(Query<double>("right_stick_deadzone"), 0.0, 20.0);
  i.stick_acceleration = Query<bool>("stick_acceleration");
  i.stick_response = GetFlagByName("stick_response");
  i.stick_look_speed_setting = Query<double>("stick_look_speed");
  i.stick_look_speed = i.stick_look_speed_setting;
  if (double env = 0; EnvSet("BOTS_STICK_LOOK_SPEED", env) && env > 0) i.stick_look_speed_env = true, i.stick_look_speed = env;  // env_look > 0 wins
  i.stick_look_speed = std::clamp(i.stick_look_speed, 1.0, 3.0);  // input::ClampLookSpeed
  i.vibration = Query<bool>("vibration");
  i.kbm = Query<bool>("kbm");
  i.kbm_sensitivity = Query<double>("kbm_sensitivity");
  i.kbm_aim_sensitivity = Query<double>("kbm_aim_sensitivity");
  i.kbm_invert_y = Query<bool>("kbm_invert_y");
  i.kbm_noise_gate_setting = Query<double>("kbm_noise_gate");
  i.kbm_noise_gate = i.kbm_noise_gate_setting;
  if (double env = 0; EnvSet("BOTS_MOUSE_GATE", env) && env >= 0) i.kbm_noise_gate_env = true, i.kbm_noise_gate = env;  // mnk_input.cpp: env_gate >= 0 wins
  i.kbm_noise_gate = std::clamp(i.kbm_noise_gate, 0.0, 8.0);
  i.kbm_noise_gate_strict_setting = Query<bool>("kbm_noise_gate_strict");
  i.kbm_noise_gate_strict = i.kbm_noise_gate_strict_setting;
  if (double env = 0; EnvSet("BOTS_MOUSE_GATE_STRICT", env) && env >= 0)  // atoi >= 0: 0 off, anything else on
    i.kbm_noise_gate_strict_env = true, i.kbm_noise_gate_strict = int(env) != 0;
  i.kbm_rest_deadband_setting = Query<double>("kbm_rest_deadband");
  i.kbm_rest_deadband = i.kbm_rest_deadband_setting;
  if (double env = 0; EnvSet("BOTS_REST_DEADBAND", env) && env >= 0) i.kbm_rest_deadband_env = true, i.kbm_rest_deadband = env;  // mnk_input.cpp: env_rest >= 0 wins
  i.kbm_rest_deadband = std::clamp(i.kbm_rest_deadband, 0.0, 2.0);
  i.kbm_prompts = Query<bool>("kbm_prompts");
  i.gyro_preset_saved = g_gyro_preset_saved.load(std::memory_order_relaxed);
  return i;
}

}  // namespace

void SetGyroPresetSaved(bool saved) { g_gyro_preset_saved.store(saved, std::memory_order_relaxed); }

void NoteInput() {
  static std::atomic<unsigned> calls{0};
  static GraphicsLogGate gate;  // shared with no one: the game thread is the only caller
  if (calls.fetch_add(1, std::memory_order_relaxed) % 30 != 0) return;  // settings change by hand: twice a second is plenty
  const std::string line = FormatInputSummary(Gather());
  const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  if (!gate.ShouldLog(line, now)) return;
  REXLOG_INFO("{}", line);
  SetInputSummary(line);
}

}  // namespace bots::diag
