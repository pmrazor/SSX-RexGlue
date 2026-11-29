// ssx - Native Vulkan D3D9 HLE renderer (Milestone M0: presenter clear + host fence timeline).

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/spirv_tools_context.h>
#include <rex/ui/vulkan/submission_tracker.h>

namespace ssx::native {

struct ShaderTestFailure {
  bool is_pixel = false;
  uint64_t ucode_hash = 0;
  uint32_t ucode_bytes = 0;
  std::string reason;
};

struct ShaderTestSnapshot {
  bool enabled = false;
  bool spirv_tools_active = false;
  uint64_t vs_calls = 0;
  uint64_t ps_calls = 0;
  uint64_t vs_translated_ok = 0;
  uint64_t vs_failed = 0;
  uint64_t ps_translated_ok = 0;
  uint64_t ps_failed = 0;
  uint64_t bad_headers = 0;
  uint64_t invalid_ucode = 0;
  uint64_t bad_descriptors = 0;
  uint64_t literal_prefixed = 0;
  std::vector<ShaderTestFailure> failures;
};

class NativeRenderer {
 public:
  static NativeRenderer& Get();

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                  rex::ui::vulkan::VulkanPresenter* presenter);
  void Shutdown();

  // Device creation hook callback (captures HAL D3DDevice* and initial fence state).
  void OnCreateDevice(uint8_t* base, uint32_t device_addr);
  uint32_t device_addr() const noexcept {
    return device_addr_.load(std::memory_order_acquire);
  }

  // Frame end: refreshes VulkanPresenter guest output with the M0 clear color and
  // advances the host fence timeline.
  void Swap(uint8_t* base, uint32_t dev, uint32_t frontbuffer);

  // Host fence timeline (replaces Xenos CP writeback fences).
  uint32_t InsertFence(uint8_t* base, uint32_t dev);
  uint32_t GetCurrentFence(uint8_t* base);
  uint32_t IsFencePending(uint8_t* base, uint32_t fence);
  void BlockOnFence(uint8_t* base, uint32_t fence);
  void BlockUntilIdle(uint8_t* base, uint32_t dev);

  // CPU worker <-> render thread async resource synchronization.
  uint64_t BlockOnAsyncResources(uint32_t flags);
  void SignalAsyncResources(uint64_t token);

  // Float shader constant shadow banks (256 vec4 VS + 256 vec4 PS).
  void SetVertexShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                                uint32_t vec4_count);
  void SetPixelShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                               uint32_t vec4_count);

  // Risk R8: track and log SetPredication r4 values.
  void OnSetPredication(uint8_t* base, uint32_t dev, uint32_t predication_select,
                        uint32_t caller_lr);

  // Dead-path trap reporting (tiling, zpass, queries, stateblocks, cmdbufs, memexport).
  void RecordDeadPathTrap(const char* name, uint32_t func_addr, uint32_t caller_lr);

  // Pre-M1 SPIR-V shader translation smoke test (--ssx_native_shader_test).
  void OnCreateShaderForTest(bool is_pixel, uint8_t* base, uint32_t func_addr);
  ShaderTestSnapshot GetShaderTestSnapshot() const;

  uint64_t swap_count() const noexcept { return swap_count_.load(std::memory_order_relaxed); }
  uint64_t dead_path_hits() const noexcept {
    return dead_path_hits_.load(std::memory_order_relaxed);
  }

  void LogSummary() const;

 private:
  NativeRenderer() = default;
  ~NativeRenderer() = default;
  NativeRenderer(const NativeRenderer&) = delete;
  NativeRenderer& operator=(const NativeRenderer&) = delete;

  static constexpr size_t kFrameSlotCount =
      rex::ui::vulkan::VulkanPresenter::kMaxActiveGuestOutputImageVersions;

  struct FrameCommandSlot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t submission_index = 0;
  };

  struct GuestOutputDescriptorSlot {
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint64_t bound_image_version = UINT64_MAX;
    uint64_t last_submission_index = 0;
  };

  uint32_t ResolveDeviceAddr(uint8_t* base, uint32_t explicit_dev) const noexcept;
  void WriteGuestFenceStateLocked(uint8_t* base, uint32_t dev) noexcept;
  void RefreshCompletedFencesLocked(uint8_t* base, uint32_t dev);
  bool SubmitEmptyFenceSignalLocked();
  void AwaitPendingAsyncResources();
  bool RefreshGuestOutputClear(
      rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext& context, uint32_t width,
      uint32_t height);

  mutable std::mutex gpu_mutex_;
  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  rex::ui::vulkan::VulkanPresenter* presenter_ = nullptr;
  std::unique_ptr<rex::ui::vulkan::VulkanSubmissionTracker> submission_tracker_;
  bool initialized_ = false;

  std::array<FrameCommandSlot, kFrameSlotCount> frame_slots_{};
  size_t next_frame_slot_ = 0;

  VkDescriptorSetLayout clear_desc_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout clear_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipeline clear_pipeline_ = VK_NULL_HANDLE;
  VkDescriptorPool clear_desc_pool_ = VK_NULL_HANDLE;
  std::array<GuestOutputDescriptorSlot, kFrameSlotCount> clear_desc_slots_{};
  size_t next_desc_slot_ = 0;

  std::atomic<uint32_t> device_addr_{0};
  uint32_t current_fence_ = 2;
  uint32_t last_inserted_fence_ = 1;
  uint32_t retired_fence_ = 1;
  std::deque<std::pair<uint32_t, uint64_t>> pending_fences_;

  std::mutex async_mutex_;
  std::condition_variable async_cv_;
  uint64_t next_async_token_ = 1;
  std::unordered_set<uint64_t> pending_async_tokens_;

  std::mutex const_mutex_;
  std::array<std::array<float, 4>, 256> vs_float_consts_{};
  std::array<std::array<float, 4>, 256> ps_float_consts_{};

  mutable std::mutex diag_mutex_;
  std::unordered_map<uint32_t, uint64_t> predication_r4_counts_;
  std::unordered_set<uint32_t> warned_dead_paths_;
  std::atomic<uint64_t> dead_path_hits_{0};
  std::atomic<uint64_t> swap_count_{0};

  mutable std::mutex shader_test_mutex_;
  bool shader_test_initialized_ = false;
  bool shader_test_enabled_ = false;
  bool shader_test_spirv_tools_ok_ = false;
  std::unique_ptr<rex::graphics::SpirvShaderTranslator> shader_test_translator_;
  std::unique_ptr<rex::ui::vulkan::SpirvToolsContext> shader_test_spirv_tools_;
  uint64_t shader_test_vs_calls_ = 0;
  uint64_t shader_test_ps_calls_ = 0;
  uint64_t shader_test_vs_ok_ = 0;
  uint64_t shader_test_vs_failed_ = 0;
  uint64_t shader_test_ps_ok_ = 0;
  uint64_t shader_test_ps_failed_ = 0;
  uint64_t shader_test_bad_headers_ = 0;
  uint64_t shader_test_invalid_ucode_ = 0;
  uint64_t shader_test_bad_descriptors_ = 0;
  uint64_t shader_test_literal_prefixed_ = 0;
  std::unordered_set<uint64_t> shader_test_vs_hashes_;
  std::unordered_set<uint64_t> shader_test_ps_hashes_;
  std::vector<ShaderTestFailure> shader_test_failures_;
};

}  // namespace ssx::native
