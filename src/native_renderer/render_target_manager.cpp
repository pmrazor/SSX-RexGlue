// ssx - Native Vulkan render target manager (Milestone M1 part C).

#include "native_renderer/render_target_manager.h"

#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

#include "native_renderer/state_decoder.h"
#include "native_renderer/vk_extra_functions.h"

namespace ssx::native {

namespace xenos = rex::graphics::xenos;

RenderTargetManager::~RenderTargetManager() { Shutdown(); }

bool RenderTargetManager::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device) {
  vulkan_device_ = vulkan_device;
  return vulkan_device_ != nullptr;
}

void RenderTargetManager::Shutdown() {
  if (vulkan_device_) {
    const auto& dfn = vulkan_device_->functions();
    const VkDevice device = vulkan_device_->device();
    for (auto& [key, rt] : targets_) {
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, rt->view);
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, rt->image);
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, rt->memory);
    }
  }
  targets_.clear();
}

RenderTarget* RenderTargetManager::GetOrCreate(const RenderTargetKey& key, VkCommandBuffer cmd) {
  if (auto it = targets_.find(key); it != targets_.end()) {
    return it->second.get();
  }
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  auto rt = std::make_unique<RenderTarget>();
  rt->key = key;
  const RtScale scale = GetRenderTargetScale(key);
  rt->guest_width = key.width;
  rt->guest_height = key.height;
  rt->scale_x = std::max(scale.x, 1u);
  rt->scale_y = std::max(scale.y, 1u);
  rt->width = rt->guest_width * rt->scale_x;
  rt->height = rt->guest_height * rt->scale_y;
  rt->samples = key.msaa == uint32_t(xenos::MsaaSamples::k4X)   ? VK_SAMPLE_COUNT_4_BIT
                : key.msaa == uint32_t(xenos::MsaaSamples::k2X) ? VK_SAMPLE_COUNT_2_BIT
                                                                 : VK_SAMPLE_COUNT_1_BIT;
  if (key.is_depth) {
    rt->format = GetHostDepthFormat(vulkan_device_, xenos::DepthRenderTargetFormat(key.format));
    rt->aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
  } else {
    rt->format = GetHostColorFormat(xenos::ColorRenderTargetFormat(key.format));
    rt->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
  }

  VkImageCreateInfo image_info{};
  image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = rt->format;
  image_info.extent = {rt->width, rt->height, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = rt->samples;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT |
                     (key.is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                   : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          vulkan_device_, image_info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal,
          rt->image, rt->memory)) {
    REXLOG_ERROR("RenderTargetManager: failed to create {}x{} {} target (vk_fmt={})", rt->width,
                 rt->height, key.is_depth ? "depth" : "color", uint32_t(rt->format));
    return nullptr;
  }

  VkImageViewCreateInfo view_info{};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = rt->image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = rt->format;
  view_info.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange(rt->aspect);
  if (dfn.vkCreateImageView(device, &view_info, nullptr, &rt->view) != VK_SUCCESS) {
    REXLOG_ERROR("RenderTargetManager: vkCreateImageView failed");
    dfn.vkDestroyImage(device, rt->image, nullptr);
    dfn.vkFreeMemory(device, rt->memory, nullptr);
    return nullptr;
  }

  // Clear to zero so EDRAM contents start deterministic.
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcAccessMask = 0;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = rt->image;
  barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange(rt->aspect);
  dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &barrier);
  if (key.is_depth) {
    VkClearDepthStencilValue clear{};
    clear.depth = 0.0f;
    clear.stencil = 0;
    ExtraVk().vkCmdClearDepthStencilImage(cmd, rt->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
                                    &barrier.subresourceRange);
  } else {
    VkClearColorValue clear{};
    dfn.vkCmdClearColorImage(cmd, rt->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
                             &barrier.subresourceRange);
  }
  rt->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  TransitionToAttachment(*rt, cmd);

  REXLOG_INFO(
      "RenderTargetManager: created {} target base={} pitch={} fmt={} msaa={} {}x{} (vk_fmt={})",
      key.is_depth ? "depth" : "color", key.edram_base, key.pitch, key.format, key.msaa,
      rt->width, rt->height, uint32_t(rt->format));
  RenderTarget* out = rt.get();
  targets_.emplace(key, std::move(rt));
  return out;
}

RenderTarget* RenderTargetManager::FindNewerColorAlias(const RenderTarget& rt) const {
  if (rt.key.is_depth || rt.key.msaa == uint32_t(xenos::MsaaSamples::k1X)) {
    return nullptr;
  }
  const RtScale sample_scale = MsaaSampleScale(rt.key.msaa);
  RenderTarget* best = nullptr;
  for (const auto& [key, candidate] : targets_) {
    if (candidate.get() == &rt || key.is_depth || key.msaa != uint32_t(xenos::MsaaSamples::k1X) ||
        key.edram_base != rt.key.edram_base || key.format != rt.key.format ||
        key.pitch != rt.key.pitch * sample_scale.x || candidate->write_seq <= rt.write_seq) {
      continue;
    }
    if (!best || candidate->write_seq > best->write_seq) {
      best = candidate.get();
    }
  }
  return best;
}

void RenderTargetManager::TransitionToAttachment(RenderTarget& rt, VkCommandBuffer cmd) {
  const VkImageLayout target = rt.key.is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                               : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  if (rt.layout == target) {
    return;
  }
  const auto& dfn = vulkan_device_->functions();
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  if (rt.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  } else if (rt.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  } else {
    barrier.srcAccessMask = 0;
  }
  barrier.dstAccessMask =
      rt.key.is_depth
          ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
          : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  barrier.oldLayout = rt.layout;
  barrier.newLayout = target;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = rt.image;
  barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange(rt.aspect);
  const VkPipelineStageFlags src_stage =
      (rt.layout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                               : VK_PIPELINE_STAGE_TRANSFER_BIT;
  dfn.vkCmdPipelineBarrier(cmd, src_stage,
                           rt.key.is_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                                           : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &barrier);
  rt.layout = target;
}

void RenderTargetManager::TransitionToTransferSrc(RenderTarget& rt, VkCommandBuffer cmd) {
  if (rt.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
    return;
  }
  const auto& dfn = vulkan_device_->functions();
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  const VkPipelineStageFlags attachment_stage =
      rt.key.is_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                      : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  VkPipelineStageFlags src_stage = attachment_stage;
  if (rt.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  } else if (rt.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
    barrier.srcAccessMask = 0;
    src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  } else {
    barrier.srcAccessMask =
        rt.key.is_depth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                        : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  }
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  barrier.oldLayout = rt.layout;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = rt.image;
  barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange(rt.aspect);
  dfn.vkCmdPipelineBarrier(cmd, src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &barrier);
  rt.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}

void RenderTargetManager::LogSummary() const {
  REXLOG_INFO("RenderTargetManager: {} host render targets", targets_.size());
  for (const auto& [key, rt] : targets_) {
    REXLOG_INFO("  {} base={} pitch={} fmt={} msaa={} {}x{}", key.is_depth ? "DS" : "RT",
                key.edram_base, key.pitch, key.format, key.msaa, key.width, key.height);
  }
}

}  // namespace ssx::native
