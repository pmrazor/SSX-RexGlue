/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 * @modified    SSX Native Renderer, 2026 - Stripped Xenos CP for HLE D3D9
 */

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

#include <rex/memory.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/system/xthread.h>
#include <rex/ui/graphics_provider.h>
#include <rex/ui/presenter.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/provider.h>

namespace ssx::native {

class NativeGraphicsSystem final : public rex::system::IGraphicsSystem {
 public:
  NativeGraphicsSystem();
  ~NativeGraphicsSystem() override;

  static NativeGraphicsSystem* Instance() noexcept {
    return instance_.load(std::memory_order_acquire);
  }

  rex::X_STATUS SetupPresentation(rex::ui::WindowedAppContext* app_context) override;
  rex::X_STATUS SetupGuestGpu(rex::runtime::FunctionDispatcher* function_dispatcher,
                         rex::system::KernelState* kernel_state) override;
  bool has_presentation() const override { return presenter_ != nullptr; }

  rex::ui::GraphicsProvider* provider() const override { return provider_.get(); }
  rex::ui::Presenter* presenter() const override { return presenter_.get(); }

  void SetInterruptCallback(uint32_t callback, uint32_t user_data) override;
  void InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) override;
  void EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) override;
  void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               bool blocking) override;

  void Shutdown() override;

  // Arm post-CreateDevice CP_RB_WPTR monitoring so any unhooked PM4 ring flush
  // after startup logs a one-shot warning.
  void MarkDeviceCreated() noexcept {
    device_created_.store(true, std::memory_order_release);
  }

  uint64_t post_init_wptr_writes() const noexcept {
    return post_init_wptr_writes_.load(std::memory_order_relaxed);
  }
  uint64_t vblank_count() const noexcept {
    return vblank_count_.load(std::memory_order_relaxed);
  }
  rex::memory::Memory* memory() const noexcept { return memory_; }

  // Blocks the calling guest thread until the VBlank interrupt clears
  // *(uint32_t*)(base + sync_flag_guest_addr) to 0 (with a short safety timeout).
  void WaitForVblankSync(uint8_t* base, uint32_t sync_flag_guest_addr);

 private:
  void CreateProvider(bool with_presentation);
  void OnHostGpuLossFromAnyThread(bool is_responsible);

  static uint32_t ReadRegisterThunk(void* ppc_context, NativeGraphicsSystem* gs, uint32_t addr);
  static void WriteRegisterThunk(void* ppc_context, NativeGraphicsSystem* gs, uint32_t addr,
                                 uint32_t value);

  uint32_t ReadRegister(uint32_t addr);
  void WriteRegister(void* ppc_context, uint32_t addr, uint32_t value);

  void MarkVblank();
  void DispatchInterruptCallback(uint32_t source, uint32_t cpu);

  static std::atomic<NativeGraphicsSystem*> instance_;

  rex::memory::Memory* memory_ = nullptr;
  rex::runtime::FunctionDispatcher* function_dispatcher_ = nullptr;
  rex::system::KernelState* kernel_state_ = nullptr;
  rex::ui::WindowedAppContext* app_context_ = nullptr;

  std::unique_ptr<rex::ui::vulkan::VulkanProvider> provider_;
  std::unique_ptr<rex::ui::Presenter> presenter_;
  bool provider_supports_presentation_ = false;

  std::atomic<uint32_t> interrupt_callback_{0};
  std::atomic<uint32_t> interrupt_callback_data_{0};

  uint32_t ring_buffer_ptr_ = 0;
  uint32_t ring_buffer_size_log2_ = 0;
  std::atomic<uint32_t> read_ptr_writeback_ptr_{0};
  uint32_t read_ptr_writeback_block_size_log2_ = 0;

  std::array<uint32_t, 0x4000> register_values_{};

  std::atomic<bool> device_created_{false};
  std::atomic<bool> warned_post_init_wptr_{false};
  std::atomic<uint64_t> post_init_wptr_writes_{0};

  std::atomic<bool> vsync_worker_running_{false};
  rex::system::object_ref<rex::system::XHostThread> vsync_worker_thread_;
  std::atomic<uint64_t> vblank_count_{0};

  std::mutex vblank_mutex_;
  std::condition_variable vblank_cv_;

  std::atomic_flag host_gpu_loss_reported_ = ATOMIC_FLAG_INIT;
};

}  // namespace ssx::native
