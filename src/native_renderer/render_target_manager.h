// ssx - Native Vulkan render target manager (Milestone M1 part C).
//
// Host color / depth-stencil images standing in for guest EDRAM surfaces
// (docs/native-renderer.md §4.3). Keyed by EDRAM base, pitch, format, MSAA and
// the D3DSurface size; EDRAM aliasing between differently-keyed surfaces is not
// emulated in M1 (each key owns its own image).

#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>

#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/device.h>

namespace ssx::native {

struct RenderTargetKey {
  uint32_t edram_base = 0;
  uint32_t pitch = 0;
  uint32_t format = 0;  // ColorRenderTargetFormat or DepthRenderTargetFormat
  uint32_t msaa = 0;    // xenos::MsaaSamples
  uint32_t is_depth = 0;
  uint32_t width = 0;
  uint32_t height = 0;

  bool operator==(const RenderTargetKey& o) const {
    return std::memcmp(this, &o, sizeof(*this)) == 0;
  }
  struct Hasher {
    size_t operator()(const RenderTargetKey& k) const {
      return size_t(rex::XXHasher<RenderTargetKey>{}(k));
    }
  };
};

struct RenderTarget {
  RenderTargetKey key;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  uint32_t width = 0;
  uint32_t height = 0;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

class RenderTargetManager {
 public:
  RenderTargetManager() = default;
  ~RenderTargetManager();
  RenderTargetManager(const RenderTargetManager&) = delete;
  RenderTargetManager& operator=(const RenderTargetManager&) = delete;

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device);
  void Shutdown();

  // Returns the render target for `key`, creating it (and recording a clear to
  // zero into `cmd`) if needed. Must be called outside dynamic rendering.
  RenderTarget* GetOrCreate(const RenderTargetKey& key, VkCommandBuffer cmd);
  RenderTarget* Find(const RenderTargetKey& key) const {
    auto it = targets_.find(key);
    return it != targets_.end() ? it->second.get() : nullptr;
  }

  // Layout transitions (outside dynamic rendering).
  void TransitionToAttachment(RenderTarget& rt, VkCommandBuffer cmd);
  void TransitionToTransferSrc(RenderTarget& rt, VkCommandBuffer cmd);

  size_t count() const { return targets_.size(); }
  void LogSummary() const;

 private:
  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  std::unordered_map<RenderTargetKey, std::unique_ptr<RenderTarget>, RenderTargetKey::Hasher>
      targets_;
};

}  // namespace ssx::native
