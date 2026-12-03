// ssx - ReXGlue Recompiled Project
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <memory>

#include <rex/cvar.h>
#include <rex/rex_app.h>

#include "auto_driver.h"
#include "d3d_trace.h"
#include "fps_overlay.h"
#include "native_renderer/d3d_hooks.h"
#include "native_renderer/native_graphics_system.h"
#include "native_renderer/native_renderer.h"
#include "native_renderer/shader_manager.h"

REXCVAR_DECLARE(bool, ssx_show_fps);

class SsxApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<SsxApp>(new SsxApp(ctx, "ssx",
        PPCImageConfig));
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    ssx::native::InitHooksMode();
    if (ssx::native::IsEnabled()) {
      config.gpu_plugin.clear();
      config.graphics = std::make_unique<ssx::native::NativeGraphicsSystem>();
    }
  }

  void OnPostSetup() override {
    ssx::native::InitHooksMode();
    ssx::D3dTraceInit();
    auto_runner_.AttachInput(runtime());
    auto_runner_.SetBeforeCloseCallback([]() {
      if (ssx::native::IsEnabled()) {
        ssx::native::NativeRenderer::Get().FlushForExit();
      }
    });
  }

  void OnPostLaunchModule(rex::system::XThread* thread) override {
    (void)thread;
    auto_runner_.Start(runtime(), window());
  }

  void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {
    if (REXCVAR_GET(ssx_show_fps)) {
      fps_overlay_ = std::make_unique<FpsOverlay>(drawer);
    }
  }
  bool OnWindowCloseRequested() override {
    FlushDiagnosticsOnce();
    return true;
  }

  void OnShutdown() override {
    FlushDiagnosticsOnce();
    fps_overlay_.reset();
  }

 private:
  void FlushDiagnosticsOnce() {
    auto_runner_.Stop();
    if (diagnostics_flushed_) {
      return;
    }
    diagnostics_flushed_ = true;
    if (ssx::native::IsEnabled()) {
      ssx::native::NativeRenderer::Get().FlushForExit();
      ssx::native::NativeRenderer::Get().LogSummary();
    }
    if (ssx::native::IsVsPatchTestEnabled()) {
      ssx::native::ShaderManager::Get().LogPatchTestSummary();
    }
    ssx::D3dTraceShutdown();
  }

  ssx::AutoRunner auto_runner_;
  std::unique_ptr<FpsOverlay> fps_overlay_;
  bool diagnostics_flushed_ = false;

  // Override virtual hooks for customization:
  // void OnPostInitLogging() override {}
  // void OnPreSetup(rex::RuntimeConfig& config) override {}
  // void OnLoadXexImage(std::string& xex_image) override {}
  // void OnPostLoadXexImage() override {}
  // void OnPostSetup() override {}
  // void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {}
  // std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override;
  // std::unique_ptr<rex::ui::AchievementNotificationDialog>
  // CreateAchievementNotificationDialog() override;
  // void OnShutdown() override {}
  // void OnConfigurePaths(rex::PathConfig& paths) override {}
};
