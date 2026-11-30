// ssx - Vulkan device functions the SDK's VulkanDevice::Functions table does not load.

#pragma once

#include <rex/logging.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/instance.h>

namespace ssx::native {

struct VkExtraFunctions {
  PFN_vkCmdCopyImage vkCmdCopyImage = nullptr;
  PFN_vkCmdBlitImage vkCmdBlitImage = nullptr;
  PFN_vkCmdResolveImage vkCmdResolveImage = nullptr;
  PFN_vkCmdClearDepthStencilImage vkCmdClearDepthStencilImage = nullptr;

  bool Load(const rex::ui::vulkan::VulkanDevice* device) {
    const auto get = device->vulkan_instance()->functions().vkGetDeviceProcAddr;
    const VkDevice dev = device->device();
    vkCmdCopyImage = reinterpret_cast<PFN_vkCmdCopyImage>(get(dev, "vkCmdCopyImage"));
    vkCmdBlitImage = reinterpret_cast<PFN_vkCmdBlitImage>(get(dev, "vkCmdBlitImage"));
    vkCmdResolveImage = reinterpret_cast<PFN_vkCmdResolveImage>(get(dev, "vkCmdResolveImage"));
    vkCmdClearDepthStencilImage = reinterpret_cast<PFN_vkCmdClearDepthStencilImage>(
        get(dev, "vkCmdClearDepthStencilImage"));
    const bool ok =
        vkCmdCopyImage && vkCmdBlitImage && vkCmdResolveImage && vkCmdClearDepthStencilImage;
    if (!ok) {
      REXLOG_ERROR("Native renderer: failed to load extra Vulkan device functions");
    }
    return ok;
  }
};

// Loaded once in NativeRenderer::Initialize.
inline VkExtraFunctions& ExtraVk() {
  static VkExtraFunctions functions;
  return functions;
}

}  // namespace ssx::native
