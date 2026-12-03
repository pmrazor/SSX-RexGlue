// ssx - In-process headless automation driver (synthetic gamepad + presenter readback).

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include <rex/cvar.h>

REXCVAR_DECLARE(std::string, ssx_auto_script);
REXCVAR_DECLARE(std::string, ssx_auto_out_dir);
REXCVAR_DECLARE(int32_t, ssx_auto_seconds);
REXCVAR_DECLARE(int32_t, ssx_auto_menu_seconds);
REXCVAR_DECLARE(int32_t, ssx_auto_shot_every);

namespace rex {
class Runtime;
namespace ui {
class Window;
}
}  // namespace rex

namespace ssx {

class AutoInputDriver;

/// Drives scripted or auto-press gamepad inputs and presenter guest-output screenshots
/// in-process so automation works cleanly on non-input/sandboxed desktops.
class AutoRunner {
 public:
  AutoRunner() = default;
  ~AutoRunner();

  AutoRunner(const AutoRunner&) = delete;
  AutoRunner& operator=(const AutoRunner&) = delete;

  static bool IsConfigured();

  /// Registers the synthetic gamepad driver on `runtime->input_system()` if configured.
  void AttachInput(rex::Runtime* runtime);

  /// Launches the background automation thread once the guest module is ready.
  void Start(rex::Runtime* runtime, rex::ui::Window* window);

  /// Signals the worker to exit early and waits for it to join.
  void Stop();

  /// Runs on the worker thread right before it requests the window close (the close path
  /// hard-exits the process, so state that must reach disk is flushed here).
  void SetBeforeCloseCallback(std::function<void()> callback) {
    before_close_ = std::move(callback);
  }

 private:
  void Run(rex::Runtime* runtime, rex::ui::Window* window);

  AutoInputDriver* driver_ = nullptr;  // Owned by rex::input::InputSystem once attached.
  std::thread worker_;
  std::mutex stop_mutex_;
  std::condition_variable stop_cv_;
  bool stop_requested_ = false;
  std::function<void()> before_close_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

}  // namespace ssx
