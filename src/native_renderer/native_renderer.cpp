// ssx - Native Vulkan D3D9 HLE renderer (Milestone M0: presenter clear + host fence timeline).

#include "native_renderer/native_renderer.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ui/vulkan/util.h>

#include "native_renderer/native_graphics_system.h"
#include "native_renderer/shader_manager.h"

namespace ssx::native {

namespace {

// Precompiled SPIR-V compute shader (Vulkan 1.0, GLSL 450):
//   layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;
//   layout(set = 0, binding = 0, rgb10_a2) uniform writeonly image2D guest_output;
//   layout(push_constant) uniform ClearConstants { vec4 clear_color; uvec2 extent; } pc;
//   void main() {
//     uvec2 pixel = gl_GlobalInvocationID.xy;
//     if (any(greaterThanEqual(pixel, pc.extent))) return;
//     imageStore(guest_output, ivec2(pixel), pc.clear_color);
//   }
constexpr uint32_t kClearGuestOutputCs[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x00000030, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x00000031, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000c,
    0x00060010, 0x00000004, 0x00000011, 0x00000010, 0x00000008, 0x00000001, 0x00030003, 0x00000002,
    0x000001c2, 0x00040005, 0x00000004, 0x6e69616d, 0x00000000, 0x00040005, 0x00000009, 0x65786970,
    0x0000006c, 0x00080005, 0x0000000c, 0x475f6c67, 0x61626f6c, 0x766e496c, 0x7461636f, 0x496e6f69,
    0x00000044, 0x00060005, 0x00000012, 0x61656c43, 0x6e6f4372, 0x6e617473, 0x00007374, 0x00060006,
    0x00000012, 0x00000000, 0x61656c63, 0x6f635f72, 0x00726f6c, 0x00050006, 0x00000012, 0x00000001,
    0x65747865, 0x0000746e, 0x00030005, 0x00000014, 0x00000000, 0x00060005, 0x00000023, 0x73657567,
    0x756f5f74, 0x74757074, 0x00000000, 0x00040047, 0x0000000c, 0x0000000b, 0x0000001c, 0x00050048,
    0x00000012, 0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x00000012, 0x00000001, 0x00000023,
    0x00000010, 0x00030047, 0x00000012, 0x00000002, 0x00040047, 0x00000023, 0x00000022, 0x00000000,
    0x00040047, 0x00000023, 0x00000021, 0x00000000, 0x00030047, 0x00000023, 0x00000019, 0x00040047,
    0x0000002f, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x00040017, 0x00000007, 0x00000006, 0x00000002,
    0x00040020, 0x00000008, 0x00000007, 0x00000007, 0x00040017, 0x0000000a, 0x00000006, 0x00000003,
    0x00040020, 0x0000000b, 0x00000001, 0x0000000a, 0x0004003b, 0x0000000b, 0x0000000c, 0x00000001,
    0x00030016, 0x00000010, 0x00000020, 0x00040017, 0x00000011, 0x00000010, 0x00000004, 0x0004001e,
    0x00000012, 0x00000011, 0x00000007, 0x00040020, 0x00000013, 0x00000009, 0x00000012, 0x0004003b,
    0x00000013, 0x00000014, 0x00000009, 0x00040015, 0x00000015, 0x00000020, 0x00000001, 0x0004002b,
    0x00000015, 0x00000016, 0x00000001, 0x00040020, 0x00000017, 0x00000009, 0x00000007, 0x00020014,
    0x0000001a, 0x00040017, 0x0000001b, 0x0000001a, 0x00000002, 0x00090019, 0x00000021, 0x00000010,
    0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000002, 0x0000000b, 0x00040020, 0x00000022,
    0x00000000, 0x00000021, 0x0004003b, 0x00000022, 0x00000023, 0x00000000, 0x00040017, 0x00000026,
    0x00000015, 0x00000002, 0x0004002b, 0x00000015, 0x00000028, 0x00000000, 0x00040020, 0x00000029,
    0x00000009, 0x00000011, 0x0004002b, 0x00000006, 0x0000002c, 0x00000010, 0x0004002b, 0x00000006,
    0x0000002d, 0x00000008, 0x0004002b, 0x00000006, 0x0000002e, 0x00000001, 0x0006002c, 0x0000000a,
    0x0000002f, 0x0000002c, 0x0000002d, 0x0000002e, 0x00050036, 0x00000002, 0x00000004, 0x00000000,
    0x00000003, 0x000200f8, 0x00000005, 0x0004003b, 0x00000008, 0x00000009, 0x00000007, 0x0004003d,
    0x0000000a, 0x0000000d, 0x0000000c, 0x0007004f, 0x00000007, 0x0000000e, 0x0000000d, 0x0000000d,
    0x00000000, 0x00000001, 0x0003003e, 0x00000009, 0x0000000e, 0x0004003d, 0x00000007, 0x0000000f,
    0x00000009, 0x00050041, 0x00000017, 0x00000018, 0x00000014, 0x00000016, 0x0004003d, 0x00000007,
    0x00000019, 0x00000018, 0x000500ae, 0x0000001b, 0x0000001c, 0x0000000f, 0x00000019, 0x0004009a,
    0x0000001a, 0x0000001d, 0x0000001c, 0x000300f7, 0x0000001f, 0x00000000, 0x000400fa, 0x0000001d,
    0x0000001e, 0x0000001f, 0x000200f8, 0x0000001e, 0x000100fd, 0x000200f8, 0x0000001f, 0x0004003d,
    0x00000021, 0x00000024, 0x00000023, 0x0004003d, 0x00000007, 0x00000025, 0x00000009, 0x0004007c,
    0x00000026, 0x00000027, 0x00000025, 0x00050041, 0x00000029, 0x0000002a, 0x00000014, 0x00000028,
    0x0004003d, 0x00000011, 0x0000002b, 0x0000002a, 0x00040063, 0x00000024, 0x00000027, 0x0000002b,
    0x000100fd, 0x00010038,
};

struct ClearPushConstants {
  float clear_color[4];
  uint32_t extent[2];
};
static_assert(sizeof(ClearPushConstants) == 24);

// Solid cobalt-blue M0 clear color so active RefreshGuestOutput frames are
// unmistakably distinct from an uninitialized / black window border.
constexpr float kM0ClearColor[4] = {0.10f, 0.24f, 0.48f, 1.0f};

inline bool IsPlausibleGuestAddr(uint32_t addr) noexcept { return addr >= 0x10000u; }

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

inline void StoreGuestU32(uint8_t* base, uint32_t addr, uint32_t value) noexcept {
  rex::memory::store_and_swap<uint32_t>(rex::memory::GuestPtr(base, addr), value);
}

}  // namespace

NativeRenderer& NativeRenderer::Get() {
  static NativeRenderer instance;
  return instance;
}

bool NativeRenderer::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                                rex::ui::vulkan::VulkanPresenter* presenter) {
  std::lock_guard lock(gpu_mutex_);
  if (initialized_) {
    return true;
  }
  if (!vulkan_device) {
    return false;
  }

  vulkan_device_ = vulkan_device;
  presenter_ = presenter;
  submission_tracker_ =
      std::make_unique<rex::ui::vulkan::VulkanSubmissionTracker>(vulkan_device_);

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  // Allocate per-frame command pools and primary command buffers.
  for (FrameCommandSlot& slot : frame_slots_) {
    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool_info.queueFamilyIndex = vulkan_device_->queue_family_graphics_compute();
    if (dfn.vkCreateCommandPool(device, &pool_info, nullptr, &slot.pool) != VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer: Failed to create Vulkan command pool");
      return false;
    }

    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = slot.pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    if (dfn.vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd) != VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer: Failed to allocate Vulkan command buffer");
      return false;
    }
    slot.submission_index = 0;
  }

  // Descriptor set layout + compute pipeline for M0 guest-output clear.
  VkDescriptorSetLayoutBinding binding{};
  binding.binding = 0;
  binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  binding.descriptorCount = 1;
  binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorSetLayoutCreateInfo set_layout_info{};
  set_layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  set_layout_info.bindingCount = 1;
  set_layout_info.pBindings = &binding;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr, &clear_desc_layout_) !=
      VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create clear descriptor set layout");
    return false;
  }

  VkPushConstantRange push_range{};
  push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push_range.offset = 0;
  push_range.size = sizeof(ClearPushConstants);

  VkPipelineLayoutCreateInfo pipeline_layout_info{};
  pipeline_layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pipeline_layout_info.setLayoutCount = 1;
  pipeline_layout_info.pSetLayouts = &clear_desc_layout_;
  pipeline_layout_info.pushConstantRangeCount = 1;
  pipeline_layout_info.pPushConstantRanges = &push_range;
  if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_info, nullptr,
                                 &clear_pipeline_layout_) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create clear pipeline layout");
    return false;
  }

  clear_pipeline_ = rex::ui::vulkan::util::CreateComputePipeline(
      vulkan_device_, clear_pipeline_layout_, kClearGuestOutputCs, sizeof(kClearGuestOutputCs));
  if (clear_pipeline_ == VK_NULL_HANDLE) {
    REXLOG_ERROR("NativeRenderer: Failed to create clear compute pipeline");
    return false;
  }

  VkDescriptorPoolSize pool_size{};
  pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  pool_size.descriptorCount = uint32_t(kFrameSlotCount);

  VkDescriptorPoolCreateInfo desc_pool_info{};
  desc_pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  desc_pool_info.maxSets = uint32_t(kFrameSlotCount);
  desc_pool_info.poolSizeCount = 1;
  desc_pool_info.pPoolSizes = &pool_size;
  if (dfn.vkCreateDescriptorPool(device, &desc_pool_info, nullptr, &clear_desc_pool_) !=
      VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create clear descriptor pool");
    return false;
  }

  std::array<VkDescriptorSetLayout, kFrameSlotCount> set_layouts;
  set_layouts.fill(clear_desc_layout_);
  std::array<VkDescriptorSet, kFrameSlotCount> allocated_sets{};

  VkDescriptorSetAllocateInfo desc_alloc_info{};
  desc_alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  desc_alloc_info.descriptorPool = clear_desc_pool_;
  desc_alloc_info.descriptorSetCount = uint32_t(kFrameSlotCount);
  desc_alloc_info.pSetLayouts = set_layouts.data();
  if (dfn.vkAllocateDescriptorSets(device, &desc_alloc_info, allocated_sets.data()) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to allocate clear descriptor sets");
    return false;
  }
  for (size_t i = 0; i < kFrameSlotCount; ++i) {
    clear_desc_slots_[i].set = allocated_sets[i];
    clear_desc_slots_[i].bound_image_version = UINT64_MAX;
    clear_desc_slots_[i].last_submission_index = 0;
  }

  if (!texture_manager_) {
    texture_manager_ = std::make_unique<TextureManager>();
  }
  if (!texture_manager_->Initialize(vulkan_device_, submission_tracker_.get())) {
    REXLOG_ERROR("NativeRenderer: Failed to initialize TextureManager");
    return false;
  }
  if (memory_) {
    texture_manager_->SetMemory(memory_);
  }

  initialized_ = true;
  ShaderManager::Get().Initialize(vulkan_device_, 1, 1);
  REXLOG_INFO("NativeRenderer: Initialized M0 Vulkan clear pipeline and fence tracker");
  return true;
}

void NativeRenderer::Shutdown() {
  {
    std::lock_guard async_lock(async_mutex_);
    pending_async_tokens_.clear();
  }
  async_cv_.notify_all();

  ShaderManager::Get().Shutdown();

  std::lock_guard lock(gpu_mutex_);
  if (!vulkan_device_) {
    return;
  }

  if (submission_tracker_) {
    submission_tracker_->AwaitAllSubmissionsCompletion();
  }
  if (texture_manager_) {
    texture_manager_->Shutdown();
  }
  if (submission_tracker_) {
    submission_tracker_->Shutdown();
    submission_tracker_.reset();
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, clear_pipeline_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                              clear_pipeline_layout_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                              clear_desc_pool_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                              clear_desc_layout_);

  for (FrameCommandSlot& slot : frame_slots_) {
    slot.cmd = VK_NULL_HANDLE;
    slot.submission_index = 0;
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyCommandPool, device, slot.pool);
  }
  for (GuestOutputDescriptorSlot& dslot : clear_desc_slots_) {
    dslot.set = VK_NULL_HANDLE;
    dslot.bound_image_version = UINT64_MAX;
    dslot.last_submission_index = 0;
  }

  pending_fences_.clear();
  presenter_ = nullptr;
  vulkan_device_ = nullptr;
  initialized_ = false;
}

void NativeRenderer::OnCreateDevice(uint8_t* base, uint32_t device_addr) {
  if (!base || !IsPlausibleGuestAddr(device_addr)) {
    return;
  }
  device_addr_.store(device_addr, std::memory_order_release);

  std::lock_guard lock(gpu_mutex_);
  const uint32_t init_current = LoadGuestU32(base, device_addr + 11036u);
  current_fence_ = (init_current >= 2u) ? init_current : 2u;
  last_inserted_fence_ = current_fence_ - 1u;
  retired_fence_ = last_inserted_fence_;
  pending_fences_.clear();
  WriteGuestFenceStateLocked(base, device_addr);

  REXLOG_INFO(
      "NativeRenderer: Captured HAL D3DDevice at 0x{:08X} (initial current_fence={}, retired={})",
      device_addr, current_fence_, retired_fence_);
}

uint32_t NativeRenderer::ResolveDeviceAddr(uint8_t* base, uint32_t explicit_dev) const noexcept {
  if (IsPlausibleGuestAddr(explicit_dev)) {
    return explicit_dev;
  }
  const uint32_t cached = device_addr_.load(std::memory_order_acquire);
  if (IsPlausibleGuestAddr(cached)) {
    return cached;
  }
  if (base) {
    // User-mode global D3DDevice** at 0x820007FC (verified from sub_8232C210).
    const uint32_t ptr_slot = LoadGuestU32(base, 0x820007FCu);
    if (IsPlausibleGuestAddr(ptr_slot)) {
      const uint32_t dev = LoadGuestU32(base, ptr_slot);
      if (IsPlausibleGuestAddr(dev)) {
        return dev;
      }
    }
  }
  return 0;
}

void NativeRenderer::WriteGuestFenceStateLocked(uint8_t* base, uint32_t dev) noexcept {
  if (!base || !IsPlausibleGuestAddr(dev)) {
    return;
  }
  StoreGuestU32(base, dev + 11036u, current_fence_);
  StoreGuestU32(base, dev + 11056u, last_inserted_fence_);
  const uint32_t wb_addr = LoadGuestU32(base, dev + 11024u);
  if (IsPlausibleGuestAddr(wb_addr)) {
    StoreGuestU32(base, wb_addr, retired_fence_);
  }
}

void NativeRenderer::RefreshCompletedFencesLocked(uint8_t* base, uint32_t dev) {
  if (!submission_tracker_) {
    retired_fence_ = last_inserted_fence_;
    pending_fences_.clear();
    WriteGuestFenceStateLocked(base, dev);
    return;
  }

  const uint64_t completed_sub = submission_tracker_->UpdateAndGetCompletedSubmission();
  while (!pending_fences_.empty() && pending_fences_.front().second <= completed_sub) {
    retired_fence_ = pending_fences_.front().first;
    pending_fences_.pop_front();
  }
  WriteGuestFenceStateLocked(base, dev);
}

bool NativeRenderer::SubmitEmptyFenceSignalLocked() {
  if (!initialized_ || !vulkan_device_ || !submission_tracker_) {
    return false;
  }
  const auto& dfn = vulkan_device_->functions();
  auto fence_acq = submission_tracker_->AcquireFenceToAdvanceSubmission();
  if (!fence_acq.fence()) {
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }
  VkResult res;
  {
    const auto queue_acq =
        vulkan_device_->AcquireQueue(vulkan_device_->queue_family_graphics_compute(), 0);
    res = dfn.vkQueueSubmit(queue_acq.queue(), 0, nullptr, fence_acq.fence());
  }
  if (res != VK_SUCCESS) {
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }
  return true;
}

uint32_t NativeRenderer::InsertFence(uint8_t* base, uint32_t dev) {
  std::lock_guard lock(gpu_mutex_);
  dev = ResolveDeviceAddr(base, dev);
  const uint32_t fence = current_fence_++;
  last_inserted_fence_ = fence;
  if (submission_tracker_) {
    pending_fences_.emplace_back(fence, submission_tracker_->GetCurrentSubmission());
  } else {
    retired_fence_ = fence;
  }
  RefreshCompletedFencesLocked(base, dev);
  return fence;
}

uint32_t NativeRenderer::GetCurrentFence(uint8_t* base) {
  std::lock_guard lock(gpu_mutex_);
  const uint32_t dev = ResolveDeviceAddr(base, 0);
  RefreshCompletedFencesLocked(base, dev);
  return current_fence_;
}

uint32_t NativeRenderer::IsFencePending(uint8_t* base, uint32_t fence) {
  if (fence == 0u) {
    return 0u;
  }
  std::lock_guard lock(gpu_mutex_);
  const uint32_t dev = ResolveDeviceAddr(base, 0);
  if (fence == current_fence_) {
    const uint32_t f = current_fence_++;
    last_inserted_fence_ = f;
    if (submission_tracker_) {
      pending_fences_.emplace_back(f, submission_tracker_->GetCurrentSubmission());
    } else {
      retired_fence_ = f;
    }
  }

  // If the queried fence is waiting on an unsubmitted batch, flush a signal now so
  // callers polling IsFencePending without calling Swap/BlockOnFence make progress.
  if (submission_tracker_ && !pending_fences_.empty()) {
    const uint64_t cur_sub = submission_tracker_->GetCurrentSubmission();
    for (const auto& [f, sub] : pending_fences_) {
      if (f == fence && sub >= cur_sub) {
        SubmitEmptyFenceSignalLocked();
        break;
      }
    }
  }

  RefreshCompletedFencesLocked(base, dev);
  return ((current_fence_ - fence) < (current_fence_ - retired_fence_)) ? 1u : 0u;
}

void NativeRenderer::BlockOnFence(uint8_t* base, uint32_t fence) {
  if (fence == 0u) {
    return;
  }
  std::lock_guard lock(gpu_mutex_);
  const uint32_t dev = ResolveDeviceAddr(base, 0);
  if (fence == current_fence_) {
    const uint32_t f = current_fence_++;
    last_inserted_fence_ = f;
    if (submission_tracker_) {
      pending_fences_.emplace_back(f, submission_tracker_->GetCurrentSubmission());
    } else {
      retired_fence_ = f;
    }
  }

  RefreshCompletedFencesLocked(base, dev);
  if ((current_fence_ - fence) >= (current_fence_ - retired_fence_)) {
    return;
  }

  if (submission_tracker_) {
    uint64_t target_sub = 0;
    for (const auto& [f, sub] : pending_fences_) {
      target_sub = std::max(target_sub, sub);
      if (f == fence) {
        break;
      }
    }
    if (target_sub >= submission_tracker_->GetCurrentSubmission()) {
      SubmitEmptyFenceSignalLocked();
    }
    if (target_sub > 0) {
      submission_tracker_->AwaitSubmissionCompletion(target_sub);
    }
    RefreshCompletedFencesLocked(base, dev);
  }

  if ((current_fence_ - fence) < (current_fence_ - retired_fence_)) {
    retired_fence_ = fence;
    while (!pending_fences_.empty() &&
           ((current_fence_ - pending_fences_.front().first) >=
            (current_fence_ - retired_fence_))) {
      pending_fences_.pop_front();
    }
    WriteGuestFenceStateLocked(base, dev);
  }
}

void NativeRenderer::BlockUntilIdle(uint8_t* base, uint32_t dev) {
  std::lock_guard lock(gpu_mutex_);
  dev = ResolveDeviceAddr(base, dev);
  if (submission_tracker_) {
    if (!pending_fences_.empty() &&
        pending_fences_.back().second >= submission_tracker_->GetCurrentSubmission()) {
      SubmitEmptyFenceSignalLocked();
    }
    submission_tracker_->AwaitAllSubmissionsCompletion();
  }
  pending_fences_.clear();
  retired_fence_ = last_inserted_fence_;
  WriteGuestFenceStateLocked(base, dev);
}

uint64_t NativeRenderer::BlockOnAsyncResources(uint32_t flags) {
  // Bit 0x2 in D3DDevice_BlockOnAsyncResources is try-only / non-blocking poll.
  std::lock_guard lock(async_mutex_);
  const uint64_t token = next_async_token_++;
  if ((flags & 0x2u) == 0u) {
    pending_async_tokens_.insert(token);
  }
  return token;
}

void NativeRenderer::SignalAsyncResources(uint64_t token) {
  if (token == 0) {
    return;
  }
  {
    std::lock_guard lock(async_mutex_);
    pending_async_tokens_.erase(token);
  }
  async_cv_.notify_all();
}

void NativeRenderer::AwaitPendingAsyncResources() {
  std::unique_lock lock(async_mutex_);
  if (pending_async_tokens_.empty()) {
    return;
  }
  if (!async_cv_.wait_for(lock, std::chrono::milliseconds(20),
                          [this]() { return pending_async_tokens_.empty(); })) {
    pending_async_tokens_.clear();
  }
}

void NativeRenderer::SetVertexShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                                              uint32_t vec4_count) {
  if (!base || !IsPlausibleGuestAddr(ptr) || start_reg >= 256u || vec4_count == 0u) {
    return;
  }
  const uint32_t count = std::min(vec4_count, 256u - start_reg);
  const auto* src = rex::memory::GuestPtr<const uint32_t*>(base, ptr);
  std::lock_guard lock(const_mutex_);
  for (uint32_t i = 0; i < count; ++i) {
    for (uint32_t c = 0; c < 4; ++c) {
      const uint32_t bits = rex::memory::load_and_swap<uint32_t>(&src[i * 4u + c]);
      vs_float_consts_[start_reg + i][c] = std::bit_cast<float>(bits);
    }
  }
}

void NativeRenderer::SetPixelShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                                             uint32_t vec4_count) {
  if (!base || !IsPlausibleGuestAddr(ptr) || start_reg >= 256u || vec4_count == 0u) {
    return;
  }
  const uint32_t count = std::min(vec4_count, 256u - start_reg);
  const auto* src = rex::memory::GuestPtr<const uint32_t*>(base, ptr);
  std::lock_guard lock(const_mutex_);
  for (uint32_t i = 0; i < count; ++i) {
    for (uint32_t c = 0; c < 4; ++c) {
      const uint32_t bits = rex::memory::load_and_swap<uint32_t>(&src[i * 4u + c]);
      ps_float_consts_[start_reg + i][c] = std::bit_cast<float>(bits);
    }
  }
}

void NativeRenderer::OnSetPredication(uint8_t* base, uint32_t dev, uint32_t predication_select,
                                      uint32_t caller_lr) {
  if (base && IsPlausibleGuestAddr(dev) && predication_select == 0u) {
    StoreGuestU32(base, dev + 13092u, 0u);
  }
  bool first_time_for_value = false;
  {
    std::lock_guard lock(diag_mutex_);
    auto& cnt = predication_r4_counts_[predication_select];
    first_time_for_value = (cnt == 0);
    ++cnt;
  }
  if (first_time_for_value) {
    if (predication_select == 0u) {
      REXLOG_INFO("NativeRenderer [R8]: SetPredication observed r4=0x{:08X} (LR=0x{:08X})",
                  predication_select, caller_lr);
    } else {
      REXLOG_WARN(
          "NativeRenderer [R8]: SetPredication observed NON-ZERO r4=0x{:08X} (LR=0x{:08X})!",
          predication_select, caller_lr);
    }
  }
}

void NativeRenderer::RecordDeadPathTrap(const char* name, uint32_t func_addr, uint32_t caller_lr) {
  dead_path_hits_.fetch_add(1, std::memory_order_relaxed);
  bool should_log = false;
  {
    std::lock_guard lock(diag_mutex_);
    should_log = warned_dead_paths_.insert(func_addr).second;
  }
  if (should_log) {
    REXLOG_ERROR("NativeRenderer DEAD-PATH TRAP: {} (0x{:08X}) called from LR=0x{:08X}!", name,
                 func_addr, caller_lr);
  }
}

bool NativeRenderer::RefreshGuestOutputClear(
    rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext& context, uint32_t width,
    uint32_t height) {
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  // Select next command slot and wait if it is still in flight on the GPU.
  FrameCommandSlot& cmd_slot = frame_slots_[next_frame_slot_];
  next_frame_slot_ = (next_frame_slot_ + 1) % kFrameSlotCount;
  if (cmd_slot.submission_index > 0) {
    submission_tracker_->AwaitSubmissionCompletion(cmd_slot.submission_index);
  }

  if (dfn.vkResetCommandPool(device, cmd_slot.pool, 0) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to reset frame command pool");
    return false;
  }

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (dfn.vkBeginCommandBuffer(cmd_slot.cmd, &begin_info) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to begin frame command buffer");
    return false;
  }

  // Find a descriptor set matching this guest output image version, or update the oldest free one.
  GuestOutputDescriptorSlot* desc_slot = nullptr;
  for (GuestOutputDescriptorSlot& candidate : clear_desc_slots_) {
    if (candidate.bound_image_version == context.image_version()) {
      desc_slot = &candidate;
      break;
    }
  }
  if (!desc_slot) {
    desc_slot = &clear_desc_slots_[next_desc_slot_];
    next_desc_slot_ = (next_desc_slot_ + 1) % kFrameSlotCount;
    if (desc_slot->last_submission_index > 0) {
      submission_tracker_->AwaitSubmissionCompletion(desc_slot->last_submission_index);
    }

    VkDescriptorImageInfo img_info{};
    img_info.sampler = VK_NULL_HANDLE;
    img_info.imageView = context.image_view();
    img_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = desc_slot->set;
    write.dstBinding = 0;
    write.dstArrayElement = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &img_info;
    dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    desc_slot->bound_image_version = context.image_version();
  }

  // Transition guest output image -> VK_IMAGE_LAYOUT_GENERAL for compute imageStore.
  VkImageMemoryBarrier to_general{};
  to_general.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_general.srcAccessMask =
      context.image_ever_written_previously()
          ? rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask
          : 0;
  to_general.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  to_general.oldLayout = context.image_ever_written_previously()
                             ? rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalLayout
                             : VK_IMAGE_LAYOUT_UNDEFINED;
  to_general.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_general.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_general.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_general.image = context.image();
  to_general.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();

  const VkPipelineStageFlags acquire_src_stage =
      context.image_ever_written_previously()
          ? VkPipelineStageFlags(rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask)
          : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  dfn.vkCmdPipelineBarrier(cmd_slot.cmd, acquire_src_stage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                           0, nullptr, 0, nullptr, 1, &to_general);

  dfn.vkCmdBindPipeline(cmd_slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, clear_pipeline_);
  dfn.vkCmdBindDescriptorSets(cmd_slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, clear_pipeline_layout_,
                              0, 1, &desc_slot->set, 0, nullptr);

  ClearPushConstants pc{};
  std::memcpy(pc.clear_color, kM0ClearColor, sizeof(kM0ClearColor));
  pc.extent[0] = width;
  pc.extent[1] = height;
  dfn.vkCmdPushConstants(cmd_slot.cmd, clear_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         sizeof(pc), &pc);

  dfn.vkCmdDispatch(cmd_slot.cmd, (width + 15u) / 16u, (height + 7u) / 8u, 1u);

  // Transition guest output image -> kGuestOutputInternalLayout for VulkanPresenter sampling.
  VkImageMemoryBarrier to_present{};
  to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_present.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  to_present.dstAccessMask = rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask;
  to_present.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_present.newLayout = rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalLayout;
  to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_present.image = context.image();
  to_present.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();

  dfn.vkCmdPipelineBarrier(
      cmd_slot.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask, 0, 0, nullptr, 0, nullptr, 1,
      &to_present);

  if (dfn.vkEndCommandBuffer(cmd_slot.cmd) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to end frame command buffer");
    return false;
  }

  const uint64_t sub_idx = submission_tracker_->GetCurrentSubmission();
  auto fence_acq = submission_tracker_->AcquireFenceToAdvanceSubmission();
  if (!fence_acq.fence()) {
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }

  VkSubmitInfo submit_info{};
  submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &cmd_slot.cmd;

  VkResult submit_res;
  {
    const auto queue_acq =
        vulkan_device_->AcquireQueue(vulkan_device_->queue_family_graphics_compute(), 0);
    submit_res = dfn.vkQueueSubmit(queue_acq.queue(), 1, &submit_info, fence_acq.fence());
  }
  if (submit_res != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: vkQueueSubmit failed ({})", int(submit_res));
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }

  cmd_slot.submission_index = sub_idx;
  desc_slot->last_submission_index = sub_idx;
  context.SetIs8bpc(true);
  return true;
}

void NativeRenderer::Swap(uint8_t* base, uint32_t dev, uint32_t frontbuffer) {
  AwaitPendingAsyncResources();

  rex::system::X_VIDEO_MODE video_mode{};
  rex::kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
  const uint32_t display_w = std::max(uint32_t(video_mode.display_width), 1280u);
  const uint32_t display_h = std::max(uint32_t(video_mode.display_height), 720u);

  uint32_t fb_w = display_w;
  uint32_t fb_h = display_h;
  if (base && IsPlausibleGuestAddr(frontbuffer)) {
    // GPUTEXTURE_FETCH_CONSTANT lives at pTexture + 28; dword_2 (+36) packs width-1 / height-1.
    const uint32_t d2 = LoadGuestU32(base, frontbuffer + 36u);
    const uint32_t w = (d2 & 0x1FFFu) + 1u;
    const uint32_t h = ((d2 >> 13) & 0x1FFFu) + 1u;
    if (w >= 64u && w <= 4096u && h >= 64u && h <= 4096u) {
      fb_w = w;
      fb_h = h;
    }
  }

  std::lock_guard lock(gpu_mutex_);
  dev = ResolveDeviceAddr(base, dev);
  if (texture_manager_) {
    texture_manager_->BeginFrame();
  }
  const uint32_t swap_fence = current_fence_++;
  last_inserted_fence_ = swap_fence;
  const uint64_t pre_swap_sub =
      submission_tracker_ ? submission_tracker_->GetCurrentSubmission() : 0;

  if (initialized_ && presenter_) {
    presenter_->RefreshGuestOutput(
        fb_w, fb_h, display_w, display_h,
        [this, fb_w, fb_h](rex::ui::Presenter::GuestOutputRefreshContext& context) {
          auto& vk_ctx = static_cast<
              rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext&>(context);
          return RefreshGuestOutputClear(vk_ctx, fb_w, fb_h);
        });
  }

  if (submission_tracker_) {
    const uint64_t post_swap_sub = submission_tracker_->GetCurrentSubmission();
    // Associate swap_fence with the submission just made (or submit a lightweight fence if
    // RefreshGuestOutput skipped calling the refresher while minimized/disconnected).
    if (post_swap_sub > pre_swap_sub) {
      pending_fences_.emplace_back(swap_fence, pre_swap_sub);
    } else if (SubmitEmptyFenceSignalLocked()) {
      pending_fences_.emplace_back(swap_fence, pre_swap_sub);
    } else {
      retired_fence_ = swap_fence;
    }
  } else {
    retired_fence_ = swap_fence;
  }

  RefreshCompletedFencesLocked(base, dev);
  if (base && IsPlausibleGuestAddr(dev)) {
    StoreGuestU32(base, dev + 15344u, swap_fence);
  }
  swap_count_.fetch_add(1, std::memory_order_relaxed);
}

void NativeRenderer::OnCreateShaderForTest(bool is_pixel, uint8_t* base, uint32_t func_addr) {
  ShaderManager::Get().OnCreateShaderForTest(is_pixel, base, func_addr);
}

ShaderTestSnapshot NativeRenderer::GetShaderTestSnapshot() const {
  return ShaderManager::Get().GetShaderTestSnapshot();
}

void NativeRenderer::LogSummary() const {
  const auto* gs = NativeGraphicsSystem::Instance();
  const uint64_t wptr_writes = gs ? gs->post_init_wptr_writes() : 0;
  const uint64_t vblanks = gs ? gs->vblank_count() : 0;

  {
    std::lock_guard lock(diag_mutex_);
    REXLOG_INFO(
        "NativeRenderer summary: swaps={}, vblanks={}, dead_path_hits={}, "
        "post_init_cp_rb_wptr_writes={}, distinct_SetPredication_r4={}",
        swap_count_.load(std::memory_order_relaxed), vblanks,
        dead_path_hits_.load(std::memory_order_relaxed), wptr_writes,
        predication_r4_counts_.size());
    for (const auto& [val, count] : predication_r4_counts_) {
      REXLOG_INFO("  SetPredication r4=0x{:08X}: {} calls", val, count);
    }
  }

  const ShaderTestSnapshot st = GetShaderTestSnapshot();
  if (st.enabled || st.vs_calls > 0 || st.ps_calls > 0) {
    REXLOG_INFO(
        "NativeRenderer shader test summary (spirv_tools={}): VS calls={} distinct(ok={}, "
        "failed={}), PS calls={} distinct(ok={}, failed={}), bad_headers={}, "
        "invalid_ucode={}, no_program_descriptor={}, literal_prefixed_programs={}",
        st.spirv_tools_active, st.vs_calls, st.vs_translated_ok, st.vs_failed, st.ps_calls,
        st.ps_translated_ok, st.ps_failed, st.bad_headers, st.invalid_ucode, st.bad_descriptors,
        st.literal_prefixed);
    for (const auto& f : st.failures) {
      REXLOG_WARN("  shader test failure [{} hash=0x{:016X} bytes={}]: {}",
                  f.is_pixel ? "PS" : "VS", f.ucode_hash, f.ucode_bytes, f.reason);
    }
  }
  if (texture_manager_) {
    texture_manager_->LogSummary();
  }
}

void NativeRenderer::SetMemory(rex::memory::Memory* memory) {
  std::lock_guard lock(gpu_mutex_);
  memory_ = memory;
  if (texture_manager_) {
    texture_manager_->SetMemory(memory_);
  }
}

void NativeRenderer::OnDrawForTextureDump(uint8_t* base, uint32_t dev) {
  std::lock_guard lock(gpu_mutex_);
  if (!initialized_ || !texture_manager_) {
    return;
  }
  if (!memory_) {
    if (auto* gs = NativeGraphicsSystem::Instance()) {
      memory_ = gs->memory();
      texture_manager_->SetMemory(memory_);
    }
  }
  texture_manager_->InspectAndDumpBoundTextures(base, ResolveDeviceAddr(base, dev));
}

}  // namespace ssx::native
