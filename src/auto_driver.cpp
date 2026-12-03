// ssx - In-process headless automation driver (synthetic gamepad + presenter readback).

#include "auto_driver.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <rex/input/input.h>
#include <rex/input/input_driver.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/ui/presenter.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

#include "png_writer.h"

REXCVAR_DEFINE_STRING(
    ssx_auto_script, "", "SSX",
    "Path to an input script file (wait/press/hold/shot/end) executed in-process.");
REXCVAR_DEFINE_STRING(
    ssx_auto_out_dir, "", "SSX",
    "Output directory for in-process automation screenshots (cp_*.png, shot_*s.png) and "
    "script_log.txt.");
REXCVAR_DEFINE_INT32(
    ssx_auto_seconds, 0, "SSX",
    "In-process automation session cap in seconds (0 = disabled unless ssx_auto_script is "
    "set, which defaults to 240).");
REXCVAR_DEFINE_INT32(
    ssx_auto_menu_seconds, 0, "SSX",
    "In default in-process auto-press mode, press only A after this many seconds (0 = "
    "alternate START and A).");
REXCVAR_DEFINE_INT32(
    ssx_auto_shot_every, 0, "SSX",
    "Seconds between periodic guest-output screenshots (shot_NNNNs.png) in in-process "
    "automation mode (0 = none).");

namespace ssx {

namespace {

using Clock = std::chrono::steady_clock;

struct VirtualPadState {
  uint16_t buttons = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  int16_t thumb_lx = 0;
  int16_t thumb_ly = 0;
  int16_t thumb_rx = 0;
  int16_t thumb_ry = 0;
};

enum class ScriptCmd { kWait, kPress, kHold, kShot, kEnd };

struct ScriptStep {
  ScriptCmd cmd = ScriptCmd::kWait;
  std::string button;
  std::string shot_name;
  std::string raw_text;
  int32_t count = 1;
  double duration = 0.0;
};

std::string ToUpperAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = char(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string TrimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

bool ApplyButtonToState(std::string_view name, VirtualPadState& st) {
  using namespace rex::input;
  const std::string up = ToUpperAscii(name);
  if (up == "A") {
    st.buttons |= X_INPUT_GAMEPAD_A;
  } else if (up == "B") {
    st.buttons |= X_INPUT_GAMEPAD_B;
  } else if (up == "X") {
    st.buttons |= X_INPUT_GAMEPAD_X;
  } else if (up == "Y") {
    st.buttons |= X_INPUT_GAMEPAD_Y;
  } else if (up == "START") {
    st.buttons |= X_INPUT_GAMEPAD_START;
  } else if (up == "BACK") {
    st.buttons |= X_INPUT_GAMEPAD_BACK;
  } else if (up == "LB") {
    st.buttons |= X_INPUT_GAMEPAD_LEFT_SHOULDER;
  } else if (up == "RB") {
    st.buttons |= X_INPUT_GAMEPAD_RIGHT_SHOULDER;
  } else if (up == "LT") {
    st.left_trigger = 0xFF;
  } else if (up == "RT") {
    st.right_trigger = 0xFF;
  } else if (up == "LS" || up == "L3") {
    st.buttons |= X_INPUT_GAMEPAD_LEFT_THUMB;
  } else if (up == "RS" || up == "R3") {
    st.buttons |= X_INPUT_GAMEPAD_RIGHT_THUMB;
  } else if (up == "UP" || up == "DPAD_UP") {
    st.buttons |= X_INPUT_GAMEPAD_DPAD_UP;
  } else if (up == "DOWN" || up == "DPAD_DOWN") {
    st.buttons |= X_INPUT_GAMEPAD_DPAD_DOWN;
  } else if (up == "LEFT" || up == "DPAD_LEFT") {
    st.buttons |= X_INPUT_GAMEPAD_DPAD_LEFT;
  } else if (up == "RIGHT" || up == "DPAD_RIGHT") {
    st.buttons |= X_INPUT_GAMEPAD_DPAD_RIGHT;
  } else if (up == "LUP") {
    st.thumb_ly = INT16_MAX;
  } else if (up == "LDOWN") {
    st.thumb_ly = -INT16_MAX;
  } else if (up == "LLEFT") {
    st.thumb_lx = -INT16_MAX;
  } else if (up == "LRIGHT") {
    st.thumb_lx = INT16_MAX;
  } else if (up == "RUP") {
    st.thumb_ry = INT16_MAX;
  } else if (up == "RDOWN") {
    st.thumb_ry = -INT16_MAX;
  } else if (up == "RLEFT") {
    st.thumb_rx = -INT16_MAX;
  } else if (up == "RRIGHT") {
    st.thumb_rx = INT16_MAX;
  } else {
    return false;
  }
  return true;
}

bool ParsePositiveFloat(const std::string& tok, double& out) {
  try {
    size_t idx = 0;
    const double v = std::stod(tok, &idx);
    if (idx != tok.size() || !std::isfinite(v) || v < 0.0) {
      return false;
    }
    out = v;
    return true;
  } catch (...) {
    return false;
  }
}

bool ParseScriptFile(const std::filesystem::path& path, std::vector<ScriptStep>& steps_out) {
  steps_out.clear();
  std::ifstream in(path);
  if (!in.is_open()) {
    REXLOG_ERROR("AutoRunner: failed to open script '{}'", path.string());
    return false;
  }
  std::string line;
  int line_no = 0;
  while (std::getline(in, line)) {
    ++line_no;
    const size_t hash = line.find('#');
    if (hash != std::string::npos) {
      line.resize(hash);
    }
    const std::string trimmed = TrimAscii(line);
    if (trimmed.empty()) {
      continue;
    }
    std::istringstream iss(trimmed);
    std::vector<std::string> tok;
    for (std::string t; iss >> t;) {
      tok.push_back(std::move(t));
    }
    const std::string cmd = ToUpperAscii(tok[0]);
    ScriptStep step;
    step.raw_text = trimmed;
    if (cmd == "WAIT") {
      if (tok.size() != 2 || !ParsePositiveFloat(tok[1], step.duration)) {
        REXLOG_ERROR("AutoRunner: script line {}: invalid wait", line_no);
        return false;
      }
      step.cmd = ScriptCmd::kWait;
    } else if (cmd == "PRESS") {
      if (tok.size() < 2 || tok.size() > 4) {
        REXLOG_ERROR("AutoRunner: script line {}: invalid press", line_no);
        return false;
      }
      VirtualPadState probe;
      if (!ApplyButtonToState(tok[1], probe)) {
        REXLOG_ERROR("AutoRunner: script line {}: unknown button '{}'", line_no, tok[1]);
        return false;
      }
      step.cmd = ScriptCmd::kPress;
      step.button = ToUpperAscii(tok[1]);
      step.count = 1;
      step.duration = 0.5;
      if (tok.size() >= 3) {
        try {
          size_t idx = 0;
          const int c = std::stoi(tok[2], &idx);
          if (idx != tok[2].size() || c < 1) {
            REXLOG_ERROR("AutoRunner: script line {}: invalid press count", line_no);
            return false;
          }
          step.count = c;
        } catch (...) {
          REXLOG_ERROR("AutoRunner: script line {}: invalid press count", line_no);
          return false;
        }
      }
      if (tok.size() >= 4 && !ParsePositiveFloat(tok[3], step.duration)) {
        REXLOG_ERROR("AutoRunner: script line {}: invalid press interval", line_no);
        return false;
      }
    } else if (cmd == "HOLD") {
      VirtualPadState probe;
      if (tok.size() != 3 || !ApplyButtonToState(tok[1], probe) ||
          !ParsePositiveFloat(tok[2], step.duration)) {
        REXLOG_ERROR("AutoRunner: script line {}: invalid hold", line_no);
        return false;
      }
      step.cmd = ScriptCmd::kHold;
      step.button = ToUpperAscii(tok[1]);
    } else if (cmd == "SHOT") {
      if (tok.size() != 2) {
        REXLOG_ERROR("AutoRunner: script line {}: invalid shot", line_no);
        return false;
      }
      step.cmd = ScriptCmd::kShot;
      step.shot_name = tok[1];
    } else if (cmd == "END") {
      if (tok.size() != 1) {
        REXLOG_ERROR("AutoRunner: script line {}: end takes no arguments", line_no);
        return false;
      }
      step.cmd = ScriptCmd::kEnd;
    } else {
      REXLOG_ERROR("AutoRunner: script line {}: unknown command '{}'", line_no, tok[0]);
      return false;
    }
    steps_out.push_back(std::move(step));
  }
  return true;
}

std::string FormatWallTime() {
  const auto now = std::chrono::system_clock::now();
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tm_now{};
#if defined(_WIN32)
  localtime_s(&tm_now, &tt);
#else
  localtime_r(&tt, &tm_now);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d", tm_now.tm_year + 1900,
                tm_now.tm_mon + 1, tm_now.tm_mday, tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
                int(ms));
  return buf;
}

}  // namespace

class AutoInputDriver final : public rex::input::InputDriver {
 public:
  using X_STATUS = rex::X_STATUS;
  using X_RESULT = rex::X_RESULT;

  AutoInputDriver() : InputDriver(nullptr, 0) {}

  static constexpr rex::input::DeviceId kDeviceId =
      static_cast<rex::input::DeviceId>(0x4155544Fu);

  X_STATUS Setup() override { return X_STATUS_SUCCESS; }

  void EnumerateDevices(std::vector<rex::input::DeviceInfo>& out) override {
    rex::input::DeviceInfo info;
    info.id = kDeviceId;
    info.name = "SSX Automation";
    info.synthetic = true;
    out.push_back(info);
  }

  X_RESULT GetDeviceCapabilities(rex::input::DeviceId id, uint32_t /*flags*/,
                                 rex::input::X_INPUT_CAPABILITIES* out_caps) override {
    if (id != kDeviceId) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    if (out_caps) {
      std::memset(out_caps, 0, sizeof(*out_caps));
      out_caps->type = 0x01;
      out_caps->sub_type = 0x01;
      out_caps->gamepad.buttons = 0xFFFF;
      out_caps->gamepad.left_trigger = 0xFF;
      out_caps->gamepad.right_trigger = 0xFF;
      out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
      out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
      out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
      out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
      out_caps->vibration.left_motor_speed = 0xFFFF;
      out_caps->vibration.right_motor_speed = 0xFFFF;
    }
    return X_ERROR_SUCCESS;
  }

  X_RESULT GetDeviceState(rex::input::DeviceId id, rex::input::X_INPUT_STATE* out_state) override {
    if (id != kDeviceId) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    std::lock_guard lock(mutex_);
    ++packet_number_;
    if (out_state) {
      out_state->packet_number = packet_number_;
      out_state->gamepad.buttons = state_.buttons;
      out_state->gamepad.left_trigger = state_.left_trigger;
      out_state->gamepad.right_trigger = state_.right_trigger;
      out_state->gamepad.thumb_lx = state_.thumb_lx;
      out_state->gamepad.thumb_ly = state_.thumb_ly;
      out_state->gamepad.thumb_rx = state_.thumb_rx;
      out_state->gamepad.thumb_ry = state_.thumb_ry;
    }
    return X_ERROR_SUCCESS;
  }

  X_RESULT SetDeviceVibration(rex::input::DeviceId id,
                              rex::input::X_INPUT_VIBRATION* /*vibration*/) override {
    return id == kDeviceId ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
  }

  X_RESULT GetDeviceKeystroke(rex::input::DeviceId id, uint32_t /*flags*/,
                              rex::input::X_INPUT_KEYSTROKE* /*out_keystroke*/) override {
    return id == kDeviceId ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
  }

  void SetState(const VirtualPadState& st) {
    std::lock_guard lock(mutex_);
    state_ = st;
  }

  void ClearState() {
    std::lock_guard lock(mutex_);
    state_ = VirtualPadState{};
  }

 private:
  std::mutex mutex_;
  VirtualPadState state_;
  uint32_t packet_number_ = 0;
};

AutoRunner::~AutoRunner() { Stop(); }

bool AutoRunner::IsConfigured() {
  return !REXCVAR_GET(ssx_auto_script).empty() || REXCVAR_GET(ssx_auto_seconds) > 0;
}

void AutoRunner::AttachInput(rex::Runtime* runtime) {
  if (!IsConfigured() || !runtime || !runtime->input_system()) {
    return;
  }
  auto driver = std::make_unique<AutoInputDriver>();
  driver_ = driver.get();
  static_cast<rex::input::InputSystem*>(runtime->input_system())->AddDriver(std::move(driver));
  REXLOG_INFO("AutoRunner: attached synthetic gamepad driver");
}

void AutoRunner::Start(rex::Runtime* runtime, rex::ui::Window* window) {
  if (!IsConfigured() || worker_.joinable()) {
    return;
  }
  {
    std::lock_guard lock(stop_mutex_);
    stop_requested_ = false;
  }
  alive_->store(true, std::memory_order_release);
  worker_ = std::thread([this, runtime, window]() { Run(runtime, window); });
}

void AutoRunner::Stop() {
  alive_->store(false, std::memory_order_release);
  {
    std::lock_guard lock(stop_mutex_);
    stop_requested_ = true;
  }
  stop_cv_.notify_all();
  if (driver_) {
    driver_->ClearState();
  }
  if (worker_.joinable()) {
    worker_.join();
  }
}

void AutoRunner::Run(rex::Runtime* runtime, rex::ui::Window* window) {
  const std::string script_path_str = REXCVAR_GET(ssx_auto_script);
  const std::string out_dir_str = REXCVAR_GET(ssx_auto_out_dir);
  int32_t max_seconds = REXCVAR_GET(ssx_auto_seconds);
  if (max_seconds <= 0 && !script_path_str.empty()) {
    max_seconds = 240;
  }
  const int32_t menu_seconds = REXCVAR_GET(ssx_auto_menu_seconds);
  const int32_t shot_every = REXCVAR_GET(ssx_auto_shot_every);

  std::filesystem::path out_dir =
      out_dir_str.empty() ? (std::filesystem::temp_directory_path() / "ssx_auto")
                          : std::filesystem::path(out_dir_str);
  std::error_code ec;
  std::filesystem::create_directories(out_dir, ec);

  std::vector<ScriptStep> steps;
  const bool has_script = !script_path_str.empty();
  if (has_script && !ParseScriptFile(script_path_str, steps)) {
    if (window) {
      auto alive = alive_;
      window->app_context().CallInUIThreadDeferred([alive, window]() {
        if (alive->load(std::memory_order_acquire) && window) {
          window->RequestClose();
        }
      });
    }
    return;
  }

  std::ofstream script_log;
  if (has_script) {
    const std::filesystem::path log_path = out_dir / "script_log.txt";
    script_log.open(log_path, std::ios::out | std::ios::trunc);
    if (script_log.is_open()) {
      script_log << "# ssx in-process AutoRunner log\n";
      script_log << "# script: " << script_path_str << "\n\n";
    }
  }
  auto write_log = [&](const std::string& msg) {
    if (script_log.is_open()) {
      script_log << "[" << FormatWallTime() << "] " << msg << "\n";
      script_log.flush();
    }
  };

  auto capture_shot = [&](const std::filesystem::path& png_path) -> bool {
    if (!runtime || !runtime->graphics_system() || !runtime->graphics_system()->presenter()) {
      return false;
    }
    rex::ui::Presenter* presenter = runtime->graphics_system()->presenter();
    rex::ui::RawImage raw;
    for (int attempt = 0; attempt < 10; ++attempt) {
      if (presenter->CaptureGuestOutput(raw) && raw.width > 0 && raw.height > 0 &&
          !raw.data.empty()) {
        return WriteRgba8Png(png_path, raw.width, raw.height, raw.data.data(), raw.stride);
      }
      std::unique_lock lock(stop_mutex_);
      if (stop_cv_.wait_for(lock, std::chrono::milliseconds(50),
                            [this]() { return stop_requested_; })) {
        return false;
      }
    }
    return false;
  };

  const Clock::time_point loop_start = Clock::now();
  double next_shot = 0.0;
  auto maybe_periodic_shot = [&]() {
    if (shot_every <= 0) {
      return;
    }
    const double t = std::chrono::duration<double>(Clock::now() - loop_start).count();
    if (t < next_shot) {
      return;
    }
    char name[32];
    std::snprintf(name, sizeof(name), "shot_%04ds.png", int(t));
    if (capture_shot(out_dir / name)) {
      REXLOG_INFO("AutoRunner: [{:.1f}s] shot {}", t, name);
    }
    while (next_shot <= t) {
      next_shot += double(shot_every);
    }
  };

  auto wait_slice = [&](double duration_s) -> bool {
    const Clock::time_point deadline =
        Clock::now() + std::chrono::duration_cast<Clock::duration>(
                           std::chrono::duration<double>(duration_s));
    while (true) {
      const double elapsed = std::chrono::duration<double>(Clock::now() - loop_start).count();
      if (max_seconds > 0 && elapsed >= double(max_seconds)) {
        return false;
      }
      maybe_periodic_shot();
      const auto remaining = deadline - Clock::now();
      if (remaining <= Clock::duration::zero()) {
        return true;
      }
      const auto slice =
          std::min(remaining, std::chrono::duration_cast<Clock::duration>(
                                  std::chrono::milliseconds(100)));
      std::unique_lock lock(stop_mutex_);
      if (stop_cv_.wait_for(lock, slice, [this]() { return stop_requested_; })) {
        return false;
      }
    }
  };

  auto hold_button = [&](std::string_view btn, double seconds) -> bool {
    VirtualPadState st;
    if (!ApplyButtonToState(btn, st) || !driver_) {
      return wait_slice(seconds);
    }
    driver_->SetState(st);
    const bool ok = wait_slice(seconds);
    driver_->ClearState();
    return ok;
  };

  if (has_script) {
    write_log("start script (" + std::to_string(steps.size()) + " steps), out=" + out_dir.string());
    size_t completed_steps = 0;
    size_t checkpoints = 0;
    bool ended_by_script = false;
    bool stop_script = false;
    for (size_t idx = 0; idx < steps.size(); ++idx) {
      const double elapsed = std::chrono::duration<double>(Clock::now() - loop_start).count();
      if (max_seconds > 0 && elapsed >= double(max_seconds)) {
        write_log("session cap reached; aborting script");
        break;
      }
      const ScriptStep& step = steps[idx];
      completed_steps = idx + 1;
      char step_hdr[256];
      std::snprintf(step_hdr, sizeof(step_hdr), "step %zu/%zu +%.3fs  %s", idx + 1, steps.size(),
                    elapsed, step.raw_text.c_str());
      write_log(step_hdr);
      switch (step.cmd) {
        case ScriptCmd::kWait:
          if (!wait_slice(step.duration)) {
            write_log("  wait cut short");
            stop_script = true;
          }
          break;
        case ScriptCmd::kPress:
          for (int32_t i = 0; i < step.count; ++i) {
            if (!hold_button(step.button, 0.08)) {
              write_log("  press cut short");
              stop_script = true;
              break;
            }
            const double post_wait =
                (i < step.count - 1 && step.duration > 0.0) ? step.duration : 0.05;
            if (!wait_slice(post_wait)) {
              write_log("  press interval cut short");
              stop_script = true;
              break;
            }
          }
          break;
        case ScriptCmd::kHold:
          if (!hold_button(step.button, step.duration)) {
            write_log("  hold cut short");
            stop_script = true;
          }
          break;
        case ScriptCmd::kShot: {
          const std::filesystem::path shot_path = out_dir / ("cp_" + step.shot_name + ".png");
          if (capture_shot(shot_path)) {
            ++checkpoints;
            write_log("  saved " + shot_path.string());
            REXLOG_INFO("AutoRunner: checkpoint cp_{}.png", step.shot_name);
          } else {
            write_log("  skipped checkpoint " + shot_path.string() + " (no guest output)");
          }
          break;
        }
        case ScriptCmd::kEnd:
          write_log("  end requested");
          ended_by_script = true;
          break;
      }
      if (ended_by_script || stop_script) {
        break;
      }
    }
    if (!ended_by_script && !stop_script) {
      write_log("script finished without 'end'; closing gracefully");
    }
    write_log("done: " + std::to_string(completed_steps) + "/" + std::to_string(steps.size()) +
              " steps, " + std::to_string(checkpoints) + " checkpoints");
  } else {
    uint64_t press_count = 0;
    while (true) {
      const double t = std::chrono::duration<double>(Clock::now() - loop_start).count();
      if (max_seconds > 0 && t >= double(max_seconds)) {
        break;
      }
      maybe_periodic_shot();
      const char* btn =
          (menu_seconds > 0 && t >= double(menu_seconds))
              ? "A"
              : ((press_count % 2u == 0u) ? "START" : "A");
      ++press_count;
      if (!hold_button(btn, 0.08)) {
        break;
      }
      if (!wait_slice(1.42)) {
        break;
      }
    }
  }

  bool expected_stop = false;
  {
    std::lock_guard lock(stop_mutex_);
    expected_stop = stop_requested_;
  }
  if (!expected_stop && window) {
    if (before_close_) {
      before_close_();
    }
    REXLOG_INFO("AutoRunner: requesting clean window close");
    auto alive = alive_;
    window->app_context().CallInUIThreadDeferred([alive, window]() {
      if (alive->load(std::memory_order_acquire) && window) {
        window->RequestClose();
      }
    });
  }
}

}  // namespace ssx
