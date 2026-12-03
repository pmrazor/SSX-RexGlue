// ssx - Native renderer GPU timestamp instrumentation (--ssx_native_gpu_timing).
//
// Each submission slot owns a VkQueryPool of timestamps. Regions are bracketed
// with two timestamps written OUTSIDE render passes (before vkCmdBeginRendering
// and after vkCmdEndRendering, around compute / copy / blit work), because
// MoltenVK on Apple Silicon only supports timestamps at Metal encoder
// boundaries. A frame starts with one timestamp at the beginning of the command
// buffer and ends with one before vkEndCommandBuffer, so the whole
// command-buffer span is known and unbracketed time is visible.
//
// Results are read with vkGetQueryPoolResults without WAIT when the slot's
// fence has completed (the slot is reused), never inside a frame.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/ui/vulkan/device.h>

REXCVAR_DECLARE(bool, ssx_native_gpu_timing);

namespace ssx::native {

enum class GpuCategory : uint32_t {
  kDrawPass = 0,
  kClearPass,
  kResolve,
  kTransfer,
  kTextureLoad,
  kPresent,
  kCount,
};

class GpuTimer {
 public:
  // A race frame records ~230 queries (~110 regions x 2 + frame start/end).
  // Kept small: MoltenVK backs a timestamp pool with an MTLCounterSampleBuffer, and
  // Apple GPUs refuse buffers above 32 KiB (4096 queries); 8192 failed silently there.
  static constexpr uint32_t kMaxQueriesPerSlot = 2048;
  static constexpr size_t kTopPassLabels = 8;

  // Creates one timestamp query pool per submission slot. Returns false (and
  // logs once) if the cvar is off or the graphics queue / device has no
  // timestamp support; the renderer then runs with timing disabled.
  bool Initialize(const rex::ui::vulkan::VulkanDevice* device, uint32_t slot_count);
  void Shutdown();
  bool enabled() const noexcept { return enabled_; }

  // Called from NativeRenderer around the per-slot command buffer. Begin
  // resets the slot's query pool, writes the frame-start timestamp and sets the
  // current command buffer; End writes the frame-end timestamp.
  void BeginSubmission(uint32_t slot, VkCommandBuffer cmd);
  void EndSubmission();
  // The command buffer was not submitted; drop the slot's pending queries.
  void AbandonSubmission();
  // Reads a completed slot's results (no WAIT) and accumulates the window.
  void Collect(uint32_t slot);
  void CollectAll();

  // Region recording. Begin is silently ignored when another region in the
  // same command buffer is still open (timestamps are not nested) or when the
  // query budget is exhausted.
  void Begin(VkCommandBuffer cmd, GpuCategory category, std::string label = {});
  void End(VkCommandBuffer cmd, uint32_t draw_count = 0);

  // Formats the once-per-second report and resets the window. Returns false
  // when timing is off. The top-passes line is empty when there are no passes.
  bool TakeReport(std::string& summary_line, std::string& top_passes_line);

 private:
  struct Region {
    GpuCategory category = GpuCategory::kDrawPass;
    std::string label;
    uint32_t draw_count = 0;
  };
  struct Slot {
    VkQueryPool pool = VK_NULL_HANDLE;
    std::vector<Region> regions;
    uint32_t query_count = 0;
    uint32_t open_region = UINT32_MAX;
    bool recording = false;
    bool submitted = false;
  };
  struct PassAggregate {
    uint64_t ns = 0;
    uint64_t count = 0;
    uint64_t draws = 0;
  };

  void WriteTimestamp(VkCommandBuffer cmd, VkQueryPool pool, uint32_t query);
  uint64_t MaskedDelta(uint64_t end, uint64_t start) const noexcept;
  double TicksToNs(uint64_t ticks) const noexcept;

  const rex::ui::vulkan::VulkanDevice* device_ = nullptr;
  std::vector<Slot> slots_;
  uint32_t slot_count_ = 0;
  std::atomic<VkCommandBuffer> current_cmd_{VK_NULL_HANDLE};
  uint32_t current_slot_ = 0;
  bool enabled_ = false;
  float timestamp_period_ = 0.0f;
  uint32_t timestamp_valid_bits_ = 0;
  uint64_t valid_mask_ = ~uint64_t(0);
  bool collect_error_logged_ = false;
  bool overflow_logged_ = false;

  std::vector<uint64_t> readback_;

  // Window accumulators (render thread, under gpu_mutex_).
  std::array<uint64_t, size_t(GpuCategory::kCount)> pending_ns_{};
  std::array<uint64_t, size_t(GpuCategory::kCount)> pending_count_{};
  uint64_t pending_span_ns_ = 0;
  uint64_t pending_frames_ = 0;
  std::unordered_map<std::string, PassAggregate> pending_passes_;
};

inline GpuTimer& GpuTiming() {
  static GpuTimer timer;
  return timer;
}

// RAII bracket for scope-shaped regions. Timestamps are written on construction
// and destruction, so both ends stay outside render passes.
class GpuTimerScope {
 public:
  GpuTimerScope(VkCommandBuffer cmd, GpuCategory category, std::string label = {})
      : cmd_(cmd), active_(GpuTiming().enabled()) {
    if (active_) {
      GpuTiming().Begin(cmd_, category, std::move(label));
    }
  }
  ~GpuTimerScope() {
    if (active_) {
      GpuTiming().End(cmd_);
    }
  }
  GpuTimerScope(const GpuTimerScope&) = delete;
  GpuTimerScope& operator=(const GpuTimerScope&) = delete;

 private:
  VkCommandBuffer cmd_;
  bool active_;
};

}  // namespace ssx::native
