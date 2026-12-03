// ssx - Native renderer GPU timestamp instrumentation (--ssx_native_gpu_timing).

#include "native_renderer/gpu_timer.h"

#include <algorithm>
#include <cstddef>

#include <rex/logging.h>

#include "native_renderer/vk_extra_functions.h"

REXCVAR_DEFINE_BOOL(
    ssx_native_gpu_timing, false, "SSX",
    "Native renderer: log per-category GPU time once per second (render passes, clears, "
    "resolves, EDRAM alias transfers, texture uploads, present) using Vulkan timestamp query "
    "pools. Timestamps are written outside render passes so it also works on MoltenVK / Apple "
    "Silicon. Off by default (no query pools are created).");

namespace ssx::native {

bool GpuTimer::Initialize(const rex::ui::vulkan::VulkanDevice* device, uint32_t slot_count) {
  Shutdown();
  if (!REXCVAR_GET(ssx_native_gpu_timing)) {
    return false;
  }
  if (!device || slot_count == 0) {
    return false;
  }
  const auto& dfn = device->functions();
  const VkPhysicalDevice physical_device = device->physical_device();
  const auto& instance_functions = device->vulkan_instance()->functions();

  VkPhysicalDeviceProperties properties{};
  instance_functions.vkGetPhysicalDeviceProperties(physical_device, &properties);
  timestamp_period_ = properties.limits.timestampPeriod;

  const uint32_t graphics_family = device->queue_family_graphics_compute();
  uint32_t family_count = 0;
  instance_functions.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count,
                                                              nullptr);
  std::vector<VkQueueFamilyProperties> families(family_count);
  if (family_count != 0) {
    instance_functions.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count,
                                                                families.data());
  }
  timestamp_valid_bits_ =
      graphics_family < family_count ? families[graphics_family].timestampValidBits : 0;
  if (timestamp_period_ <= 0.0f || timestamp_valid_bits_ == 0) {
    REXLOG_WARN(
        "NativeRenderer gpu: GPU timestamps are not supported on the graphics queue "
        "(period={} ns, valid_bits={}); --ssx_native_gpu_timing disabled",
        double(timestamp_period_), timestamp_valid_bits_);
    timestamp_period_ = 0.0f;
    timestamp_valid_bits_ = 0;
    return false;
  }
  valid_mask_ =
      timestamp_valid_bits_ >= 64 ? ~uint64_t(0) : ((uint64_t(1) << timestamp_valid_bits_) - 1u);

  device_ = device;
  slot_count_ = slot_count;
  slots_.resize(slot_count);
  for (uint32_t i = 0; i < slot_count; ++i) {
    VkQueryPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    pool_info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    pool_info.queryCount = kMaxQueriesPerSlot;
    if (dfn.vkCreateQueryPool(device->device(), &pool_info, nullptr, &slots_[i].pool) !=
        VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer gpu: failed to create a timestamp query pool; timing disabled");
      Shutdown();
      return false;
    }
  }
  enabled_ = true;
  collect_error_logged_ = false;
  overflow_logged_ = false;
  REXLOG_INFO(
      "NativeRenderer gpu: timestamp timing enabled (period={} ns, valid_bits={}, {} queries x "
      "{} slots)",
      double(timestamp_period_), timestamp_valid_bits_, kMaxQueriesPerSlot, slot_count_);
  return true;
}

void GpuTimer::Shutdown() {
  if (device_) {
    const auto& dfn = device_->functions();
    for (Slot& slot : slots_) {
      if (slot.pool != VK_NULL_HANDLE) {
        dfn.vkDestroyQueryPool(device_->device(), slot.pool, nullptr);
        slot.pool = VK_NULL_HANDLE;
      }
    }
  }
  slots_.clear();
  slot_count_ = 0;
  current_cmd_.store(VK_NULL_HANDLE, std::memory_order_relaxed);
  enabled_ = false;
  device_ = nullptr;
  timestamp_period_ = 0.0f;
  timestamp_valid_bits_ = 0;
  valid_mask_ = ~uint64_t(0);
}

void GpuTimer::WriteTimestamp(VkCommandBuffer cmd, VkQueryPool pool, uint32_t query) {
  // BOTTOM_OF_PIPE keeps consecutive regions monotonic: the timestamp is written
  // after the previous commands complete. On MoltenVK this lands on a Metal
  // encoder boundary, which is the only place timestamps are allowed there.
  ExtraVk().vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, query);
}

uint64_t GpuTimer::MaskedDelta(uint64_t end, uint64_t start) const noexcept {
  const uint64_t delta = end - start;
  if (timestamp_valid_bits_ >= 64) {
    return end >= start ? delta : 0;
  }
  return delta & valid_mask_;
}

double GpuTimer::TicksToNs(uint64_t ticks) const noexcept {
  return double(ticks) * double(timestamp_period_);
}

void GpuTimer::BeginSubmission(uint32_t slot, VkCommandBuffer cmd) {
  if (!enabled_ || slot >= slot_count_ || cmd == VK_NULL_HANDLE) {
    return;
  }
  Slot& slot_data = slots_[slot];
  slot_data.regions.clear();
  slot_data.query_count = 0;
  slot_data.open_region = UINT32_MAX;
  slot_data.recording = true;
  slot_data.submitted = false;
  current_slot_ = slot;
  current_cmd_.store(cmd, std::memory_order_relaxed);
  // The slot's previous submission was awaited before this command buffer was
  // begun, so resetting the pool here never races with in-flight queries.
  device_->functions().vkCmdResetQueryPool(cmd, slot_data.pool, 0, kMaxQueriesPerSlot);
  WriteTimestamp(cmd, slot_data.pool, slot_data.query_count++);
}

void GpuTimer::EndSubmission() {
  if (!enabled_) {
    return;
  }
  const VkCommandBuffer cmd = current_cmd_.load(std::memory_order_relaxed);
  if (cmd == VK_NULL_HANDLE) {
    return;
  }
  Slot& slot = slots_[current_slot_];
  if (!slot.recording) {
    current_cmd_.store(VK_NULL_HANDLE, std::memory_order_relaxed);
    return;
  }
  if (slot.open_region != UINT32_MAX) {
    WriteTimestamp(cmd, slot.pool, slot.query_count++);
    slot.open_region = UINT32_MAX;
  }
  if (slot.query_count < kMaxQueriesPerSlot) {
    WriteTimestamp(cmd, slot.pool, slot.query_count++);
  }
  slot.recording = false;
  slot.submitted = slot.query_count >= 2;
  current_cmd_.store(VK_NULL_HANDLE, std::memory_order_relaxed);
}

void GpuTimer::AbandonSubmission() {
  if (!enabled_) {
    return;
  }
  Slot& slot = slots_[current_slot_];
  slot.recording = false;
  slot.submitted = false;
  slot.open_region = UINT32_MAX;
  current_cmd_.store(VK_NULL_HANDLE, std::memory_order_relaxed);
}

void GpuTimer::Begin(VkCommandBuffer cmd, GpuCategory category, std::string label) {
  if (!enabled_ || cmd != current_cmd_.load(std::memory_order_relaxed)) {
    return;
  }
  Slot& slot = slots_[current_slot_];
  if (!slot.recording || slot.open_region != UINT32_MAX) {
    return;
  }
  // Reserve two queries for this region plus one for the frame-end timestamp.
  if (slot.query_count + 3u > kMaxQueriesPerSlot) {
    if (!overflow_logged_) {
      overflow_logged_ = true;
      REXLOG_WARN(
          "NativeRenderer gpu: timestamp query pool exhausted ({} regions); remaining GPU work in "
          "this submission is not timed",
          slot.regions.size());
    }
    return;
  }
  WriteTimestamp(cmd, slot.pool, slot.query_count++);
  slot.regions.push_back(Region{category, std::move(label), 0});
  slot.open_region = uint32_t(slot.regions.size() - 1u);
}

void GpuTimer::End(VkCommandBuffer cmd, uint32_t draw_count) {
  if (!enabled_ || cmd != current_cmd_.load(std::memory_order_relaxed)) {
    return;
  }
  Slot& slot = slots_[current_slot_];
  if (!slot.recording || slot.open_region == UINT32_MAX) {
    return;
  }
  Region& region = slot.regions[slot.open_region];
  region.draw_count = draw_count;
  // A pass with no draws is a clear-only pass, not a draw pass.
  if (region.category == GpuCategory::kDrawPass && draw_count == 0) {
    region.category = GpuCategory::kClearPass;
  }
  WriteTimestamp(cmd, slot.pool, slot.query_count++);
  slot.open_region = UINT32_MAX;
}

void GpuTimer::Collect(uint32_t slot) {
  if (!enabled_ || slot >= slot_count_) {
    return;
  }
  Slot& slot_data = slots_[slot];
  if (!slot_data.submitted) {
    return;
  }
  const uint32_t query_count = slot_data.query_count;
  if (query_count < 2) {
    slot_data.submitted = false;
    slot_data.regions.clear();
    return;
  }
  if (readback_.size() < query_count) {
    readback_.resize(query_count);
  }
  const VkResult result = ExtraVk().vkGetQueryPoolResults(
      device_->device(), slot_data.pool, 0, query_count, query_count * sizeof(uint64_t),
      readback_.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
  if (result == VK_NOT_READY) {
    // The slot's fence has completed, so this should not happen; keep the data
    // for a later Collect (the pool is not reset until the slot is reused).
    return;
  }
  if (result != VK_SUCCESS) {
    if (!collect_error_logged_) {
      collect_error_logged_ = true;
      REXLOG_WARN("NativeRenderer gpu: vkGetQueryPoolResults failed ({}); dropping the window",
                  int(result));
    }
    slot_data.submitted = false;
    slot_data.regions.clear();
    return;
  }

  const uint64_t frame_start = readback_[0];
  const uint64_t frame_end = readback_[query_count - 1u];
  if (frame_start == 0 && frame_end == 0) {
    // Some drivers (MoltenVK when it cannot allocate the counter buffer) accept the
    // pool but never write timestamps; report it instead of printing zeros.
    if (!collect_error_logged_) {
      collect_error_logged_ = true;
      REXLOG_WARN("NativeRenderer gpu: the driver returned zero timestamps; timing results are "
                  "not available on this device");
    }
    slot_data.submitted = false;
    slot_data.regions.clear();
    return;
  }
  pending_span_ns_ += uint64_t(TicksToNs(MaskedDelta(frame_end, frame_start)));
  ++pending_frames_;

  for (size_t i = 0; i < slot_data.regions.size(); ++i) {
    const uint64_t start = readback_[1u + i * 2u];
    const uint64_t end = readback_[2u + i * 2u];
    const uint64_t ns = uint64_t(TicksToNs(MaskedDelta(end, start)));
    const Region& region = slot_data.regions[i];
    const size_t category = size_t(region.category);
    if (category >= size_t(GpuCategory::kCount)) {
      continue;
    }
    pending_ns_[category] += ns;
    ++pending_count_[category];
    if (region.category == GpuCategory::kDrawPass ||
        region.category == GpuCategory::kClearPass) {
      PassAggregate& aggregate = pending_passes_[region.label];
      aggregate.ns += ns;
      ++aggregate.count;
      aggregate.draws += region.draw_count;
    }
  }

  slot_data.submitted = false;
  slot_data.regions.clear();
}

void GpuTimer::CollectAll() {
  for (uint32_t slot = 0; slot < slot_count_; ++slot) {
    Collect(slot);
  }
}

bool GpuTimer::TakeReport(std::string& summary_line, std::string& top_passes_line) {
  top_passes_line.clear();
  if (!enabled_) {
    return false;
  }
  const double frames = double(std::max<uint64_t>(pending_frames_, 1));
  auto category_ms = [&](GpuCategory category) {
    return double(pending_ns_[size_t(category)]) * 1e-6 / frames;
  };
  auto category_count = [&](GpuCategory category) {
    return double(pending_count_[size_t(category)]) / frames;
  };
  const double span_ms = double(pending_span_ns_) * 1e-6 / frames;
  double bracketed_ms = 0.0;
  for (size_t i = 0; i < size_t(GpuCategory::kCount); ++i) {
    bracketed_ms += double(pending_ns_[i]) * 1e-6 / frames;
  }
  const double other_ms = std::max(span_ms - bracketed_ms, 0.0);
  const double pass_count =
      category_count(GpuCategory::kDrawPass) + category_count(GpuCategory::kClearPass);
  summary_line = fmt::format(
      "NativeRenderer gpu: frame={:.2f} ms passes={:.2f} (N={:.1f}) resolves={:.2f} (N={:.1f}) "
      "transfers={:.2f} (N={:.1f}) texload={:.2f} (N={:.1f}) present={:.2f} (N={:.1f}) "
      "other={:.2f} bracketed={:.2f}",
      span_ms, category_ms(GpuCategory::kDrawPass) + category_ms(GpuCategory::kClearPass),
      pass_count, category_ms(GpuCategory::kResolve), category_count(GpuCategory::kResolve),
      category_ms(GpuCategory::kTransfer), category_count(GpuCategory::kTransfer),
      category_ms(GpuCategory::kTextureLoad), category_count(GpuCategory::kTextureLoad),
      category_ms(GpuCategory::kPresent), category_count(GpuCategory::kPresent), other_ms,
      bracketed_ms);

  if (!pending_passes_.empty()) {
    std::vector<std::pair<const std::string*, const PassAggregate*>> sorted;
    sorted.reserve(pending_passes_.size());
    for (const auto& entry : pending_passes_) {
      sorted.emplace_back(&entry.first, &entry.second);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
      if (a.second->ns != b.second->ns) {
        return a.second->ns > b.second->ns;
      }
      return *a.first < *b.first;
    });
    const size_t count = std::min(sorted.size(), kTopPassLabels);
    top_passes_line = "NativeRenderer gpu: top passes:";
    for (size_t i = 0; i < count; ++i) {
      const PassAggregate& aggregate = *sorted[i].second;
      const double pass_ms = double(aggregate.ns) * 1e-6 / frames;
      const double passes_per_frame = double(aggregate.count) / frames;
      const double draws_per_pass =
          aggregate.count ? double(aggregate.draws) / double(aggregate.count) : 0.0;
      top_passes_line += fmt::format(" {}={:.2f} ms/f (n={:.1f}/f, draws/pass={:.1f})",
                                     *sorted[i].first, pass_ms, passes_per_frame, draws_per_pass);
    }
  }

  pending_ns_.fill(0);
  pending_count_.fill(0);
  pending_span_ns_ = 0;
  pending_frames_ = 0;
  pending_passes_.clear();
  return true;
}

}  // namespace ssx::native
