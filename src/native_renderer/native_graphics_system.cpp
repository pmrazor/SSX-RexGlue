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

#include "native_renderer/native_graphics_system.h"

#include <algorithm>
#include <chrono>

#include <rex/assert.h>
#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/thread.h>
#include <rex/ui/windowed_app_context.h>

#include "native_renderer/native_renderer.h"

using rex::X_STATUS;  // needed by the X_STATUS_* macros

namespace ssx::native {

std::atomic<NativeGraphicsSystem*> NativeGraphicsSystem::instance_{nullptr};

NativeGraphicsSystem::NativeGraphicsSystem() {
  instance_.store(this, std::memory_order_release);
}

NativeGraphicsSystem::~NativeGraphicsSystem() {
  Shutdown();
  NativeGraphicsSystem* expected = this;
  instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void NativeGraphicsSystem::CreateProvider(bool with_presentation) {
  provider_ = rex::ui::vulkan::VulkanProvider::Create(true, with_presentation);
  if (!provider_) {
    provider_ = rex::ui::vulkan::VulkanProvider::Create(false, with_presentation);
  }
}

rex::X_STATUS NativeGraphicsSystem::SetupPresentation(rex::ui::WindowedAppContext* app_context) {
  if (presenter_) {
    return X_STATUS_SUCCESS;
  }

  if (!provider_) {
    CreateProvider(true);
    if (!provider_) {
      REXLOG_ERROR("NativeGraphicsSystem: Unable to create VulkanProvider");
      return X_STATUS_UNSUCCESSFUL;
    }
    provider_supports_presentation_ = true;
  } else if (!provider_supports_presentation_) {
    REXLOG_ERROR(
        "NativeGraphicsSystem: SetupPresentation called after headless SetupGuestGpu; "
        "call order is reversed");
    return X_STATUS_UNSUCCESSFUL;
  }

  app_context_ = app_context;
  auto loss_cb = [this](bool is_responsible, bool /*statically_from_ui_thread*/) {
    OnHostGpuLossFromAnyThread(is_responsible);
  };
  if (app_context_) {
    app_context_->CallInUIThreadSynchronous(
        [this, loss_cb]() { presenter_ = provider_->CreatePresenter(loss_cb); });
  } else {
    presenter_ = provider_->CreatePresenter(loss_cb);
  }

  if (!presenter_) {
    REXLOG_ERROR("NativeGraphicsSystem: Unable to create VulkanPresenter");
    return X_STATUS_UNSUCCESSFUL;
  }

  auto* vulkan_presenter = static_cast<rex::ui::vulkan::VulkanPresenter*>(presenter_.get());
  if (!NativeRenderer::Get().Initialize(provider_->vulkan_device(), vulkan_presenter)) {
    REXLOG_ERROR("NativeGraphicsSystem: Unable to initialize NativeRenderer");
    return X_STATUS_UNSUCCESSFUL;
  }

  REXLOG_INFO("NativeGraphicsSystem: Presentation initialized (VulkanPresenter, no Xenos CP)");
  return X_STATUS_SUCCESS;
}

rex::X_STATUS NativeGraphicsSystem::SetupGuestGpu(
    rex::runtime::FunctionDispatcher* function_dispatcher,
    rex::system::KernelState* kernel_state) {
  memory_ = function_dispatcher->memory();
  function_dispatcher_ = function_dispatcher;
  kernel_state_ = kernel_state;
  NativeRenderer::Get().SetMemory(memory_);

  if (!provider_) {
    CreateProvider(false);
    if (!provider_) {
      REXLOG_ERROR("NativeGraphicsSystem: Unable to create headless VulkanProvider");
      return X_STATUS_UNSUCCESSFUL;
    }
    provider_supports_presentation_ = false;
    if (!NativeRenderer::Get().Initialize(provider_->vulkan_device(), nullptr)) {
      REXLOG_ERROR("NativeGraphicsSystem: Unable to initialize headless NativeRenderer");
      return X_STATUS_UNSUCCESSFUL;
    }
  }

  // Register GPU MMIO range (0x7FC80000..0x7FC8FFFF) so VdInitializeEngines,
  // Direct3D_CreateDevice, and the VBlank interrupt handler see expected GPU registers.
  memory_->AddVirtualMappedRange(0x7FC80000, 0xFFFF0000, 0x0000FFFF, this,
                                 reinterpret_cast<rex::runtime::MMIOReadCallback>(ReadRegisterThunk),
                                 reinterpret_cast<rex::runtime::MMIOWriteCallback>(WriteRegisterThunk));

  // Start guest VBlank worker thread based on the configured guest video mode.
  vsync_worker_running_.store(true, std::memory_order_release);
  vsync_worker_thread_ = rex::system::object_ref<rex::system::XHostThread>(
      new rex::system::XHostThread(kernel_state_, 128 * 1024, 0, [this]() {
        rex::system::X_VIDEO_MODE video_mode{};
        rex::kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
        const double refresh_rate_hz = std::max(1.0, double(float(video_mode.refresh_rate)));
        const uint64_t guest_tick_frequency = rex::chrono::Clock::guest_tick_frequency();
        const uint64_t vsync_interval_ticks =
            std::max(uint64_t(1), uint64_t(double(guest_tick_frequency) / refresh_rate_hz));
        uint64_t last_frame_time = rex::chrono::Clock::QueryGuestTickCount();
        while (vsync_worker_running_.load(std::memory_order_acquire)) {
          const uint64_t current_time = rex::chrono::Clock::QueryGuestTickCount();
          while (current_time - last_frame_time >= vsync_interval_ticks) {
            MarkVblank();
            last_frame_time += vsync_interval_ticks;
          }
          rex::thread::Sleep(std::chrono::milliseconds(1));
        }
        return 0;
      }));
  vsync_worker_thread_->set_name("GPU VSync");
  vsync_worker_thread_->Create();

  REXLOG_INFO("NativeGraphicsSystem: Guest GPU MMIO + VBlank thread active");
  return X_STATUS_SUCCESS;
}

void NativeGraphicsSystem::Shutdown() {
  if (vsync_worker_thread_) {
    vsync_worker_running_.store(false, std::memory_order_release);
    vblank_cv_.notify_all();
    vsync_worker_thread_->Wait(0, 0, 0, nullptr);
    vsync_worker_thread_.reset();
  }

  // Destroy NativeRenderer's Vulkan pipelines/pools/fences while VulkanDevice is alive.
  NativeRenderer::Get().Shutdown();

  if (presenter_) {
    if (app_context_) {
      app_context_->CallInUIThreadSynchronous([this]() { presenter_.reset(); });
    }
    presenter_.reset();
  }

  provider_.reset();
}

void NativeGraphicsSystem::OnHostGpuLossFromAnyThread(bool /*is_responsible*/) {
  if (host_gpu_loss_reported_.test_and_set(std::memory_order_relaxed)) {
    return;
  }
  rex::FatalError("Graphics device lost in NativeGraphicsSystem");
}

void NativeGraphicsSystem::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  ring_buffer_ptr_ = ptr;
  ring_buffer_size_log2_ = size_log2;
  REXLOG_INFO("NativeGraphicsSystem: InitializeRingBuffer(ptr=0x{:08X}, size_log2={})", ptr,
              size_log2);
}

void NativeGraphicsSystem::EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
  read_ptr_writeback_ptr_.store(ptr, std::memory_order_release);
  read_ptr_writeback_block_size_log2_ = block_size_log2;
  if (ptr != 0 && memory_) {
    uint8_t* wb = memory_->TranslatePhysical(ptr);
    if (wb) {
      rex::memory::store_and_swap<uint32_t>(wb, 0u);
    }
  }
  REXLOG_INFO("NativeGraphicsSystem: EnableReadPointerWriteBack(ptr=0x{:08X}, block_log2={})", ptr,
              block_size_log2);
}

void NativeGraphicsSystem::SetInterruptCallback(uint32_t callback, uint32_t user_data) {
  interrupt_callback_.store(callback, std::memory_order_release);
  interrupt_callback_data_.store(user_data, std::memory_order_release);
  REXLOG_INFO("NativeGraphicsSystem: SetInterruptCallback(0x{:08X}, 0x{:08X})", callback,
              user_data);
}

void NativeGraphicsSystem::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                   uint32_t /*title_id*/, bool /*blocking*/) {
  // Loads the persistent shader / pipeline cache and starts the pre-warm workers
  // (asynchronous; the guest's main thread starts right after this returns).
  NativeRenderer::Get().InitializeShaderStorage(cache_root);
}

uint32_t NativeGraphicsSystem::ReadRegisterThunk(void* /*ppc_context*/, NativeGraphicsSystem* gs,
                                                 uint32_t addr) {
  return gs->ReadRegister(addr);
}

void NativeGraphicsSystem::WriteRegisterThunk(void* ppc_context, NativeGraphicsSystem* gs,
                                              uint32_t addr, uint32_t value) {
  gs->WriteRegister(ppc_context, addr, value);
}

uint32_t NativeGraphicsSystem::ReadRegister(uint32_t addr) {
  const uint32_t r = (addr & 0xFFFFu) / 4u;
  switch (r) {
    case 0x0F00:  // RB_EDRAM_TIMING
      return 0x08100748u;
    case 0x0F01:  // RB_BC_CONTROL
      return 0x0000200Eu;
    case 0x194C: {  // R500_D1MODE_V_COUNTER
      rex::system::X_VIDEO_MODE video_mode{};
      rex::kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
      return std::min(uint32_t(video_mode.display_height), uint32_t(0x0FFFu));
    }
    case 0x1951:  // D1MODE_INT_STATUS (vblank)
      return 1u;
    case 0x1961: {  // AVIVO_D1MODE_VIEWPORT_SIZE
      rex::system::X_VIDEO_MODE video_mode{};
      rex::kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
      const uint32_t w = std::min(uint32_t(video_mode.display_width), uint32_t(0x0FFFu));
      const uint32_t h = std::min(uint32_t(video_mode.display_height), uint32_t(0x0FFFu));
      return (w << 16) | h;
    }
    default:
      break;
  }
  return register_values_[r];
}

void NativeGraphicsSystem::WriteRegister(void* ppc_context, uint32_t addr, uint32_t value) {
  const uint32_t r = (addr & 0xFFFFu) / 4u;
  switch (r) {
    case 0x01C5: {  // CP_RB_WPTR
      const uint32_t wb_phys = read_ptr_writeback_ptr_.load(std::memory_order_acquire);
      if (wb_phys != 0 && memory_) {
        uint8_t* wb = memory_->TranslatePhysical(wb_phys);
        if (wb) {
          rex::memory::store_and_swap<uint32_t>(wb, value);
        }
      }
      if (device_created_.load(std::memory_order_acquire)) {
        post_init_wptr_writes_.fetch_add(1, std::memory_order_relaxed);
        if (!warned_post_init_wptr_.exchange(true, std::memory_order_relaxed)) {
          uint32_t lr = 0;
          uint32_t caller1 = 0;
          uint32_t caller2 = 0;
          if (ppc_context && memory_) {
            const auto* ctx = static_cast<const PPCContext*>(ppc_context);
            lr = static_cast<uint32_t>(ctx->lr);
            uint8_t* vbase = memory_->virtual_membase();
            const uint32_t sp0 = ctx->r1.u32;
            if (vbase && sp0 >= 0x10000u) {
              const uint32_t sp1 =
                  rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr(vbase, sp0));
              if (sp1 >= 0x10000u) {
                caller1 = rex::memory::load_and_swap<uint32_t>(
                    rex::memory::GuestPtr(vbase, sp1 - 8u));
                const uint32_t sp2 =
                    rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr(vbase, sp1));
                if (sp2 >= 0x10000u) {
                  caller2 = rex::memory::load_and_swap<uint32_t>(
                      rex::memory::GuestPtr(vbase, sp2 - 8u));
                }
              }
            }
          }
          REXLOG_WARN(
              "NativeGraphicsSystem: post-init CP_RB_WPTR write (wptr=0x{:X}, LR=0x{:08X}, "
              "caller1=0x{:08X}, caller2=0x{:08X}) - an API still emitted PM4!",
              value, lr, caller1, caller2);
        }
      }
      break;
    }
    case 0x1844:  // AVIVO_D1GRPH_PRIMARY_SURFACE_ADDRESS
      break;
    default:
      break;
  }
  register_values_[r] = value;
}

void NativeGraphicsSystem::DispatchInterruptCallback(uint32_t source, uint32_t cpu) {
  const uint32_t callback = interrupt_callback_.load(std::memory_order_acquire);
  if (!callback || !function_dispatcher_) {
    return;
  }
  const uint32_t user_data = interrupt_callback_data_.load(std::memory_order_acquire);

  auto* thread = rex::system::XThread::GetCurrentThread();
  assert_not_null(thread);
  if (cpu == 0xFFFFFFFFu) {
    cpu = 2;
  }
  thread->SetActiveCpu(cpu);

  uint64_t args[] = {source, user_data};
  function_dispatcher_->ExecuteInterrupt(thread->thread_state(), callback, args,
                                         rex::countof(args));
}

void NativeGraphicsSystem::MarkVblank() {
  vblank_count_.fetch_add(1, std::memory_order_relaxed);
  DispatchInterruptCallback(0, 2);
  {
    std::lock_guard lock(vblank_mutex_);
  }
  vblank_cv_.notify_all();
}

void NativeGraphicsSystem::WaitForVblankSync(uint8_t* base, uint32_t sync_flag_guest_addr) {
  if (!base || sync_flag_guest_addr < 0x10000u) {
    return;
  }
  auto is_cleared = [&]() noexcept {
    if (!vsync_worker_running_.load(std::memory_order_acquire)) {
      return true;
    }
    return rex::memory::load_and_swap<uint32_t>(
               rex::memory::GuestPtr<const void*>(base, sync_flag_guest_addr)) == 0u;
  };
  if (is_cleared()) {
    return;
  }

  std::unique_lock lock(vblank_mutex_);
  if (!vblank_cv_.wait_for(lock, std::chrono::milliseconds(25), is_cleared)) {
    // Safety fallback (e.g. during shutdown or if interrupt callback was not yet set):
    // clear the pending flag so the render thread never stalls indefinitely.
    rex::memory::store_and_swap<uint32_t>(rex::memory::GuestPtr(base, sync_flag_guest_addr), 0u);
  }
}

}  // namespace ssx::native
