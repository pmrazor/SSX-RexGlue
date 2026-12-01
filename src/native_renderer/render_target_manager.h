// ssx - Native Vulkan render target manager (Milestone M1 part C).
//
// Host color / depth-stencil images standing in for guest EDRAM surfaces
// (docs/native-renderer.md §4.3). Keyed by EDRAM base, pitch, format, MSAA and
// the D3DSurface size; EDRAM aliasing between differently-keyed surfaces is not
// emulated in M1 (each key owns its own image).

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>

#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/device.h>

namespace ssx::native {

struct RtScale {
  uint32_t x = 1;
  uint32_t y = 1;
};

struct HostRect2D {
  int32_t x = 0;
  int32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
};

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

// Single routing point for guest -> host render-target resolution scaling (1x until M4).
inline constexpr RtScale GetRenderTargetScale(const RenderTargetKey& /*key*/) noexcept {
  return {1u, 1u};
}

// Clamps a guest-pixel rectangle to [0, guest_limit_w] x [0, guest_limit_h] and maps it to host
// image coordinates using `scale`.
inline HostRect2D ScaleGuestRectToHost(int32_t guest_x1, int32_t guest_y1, int32_t guest_x2,
                                       int32_t guest_y2, uint32_t guest_limit_w,
                                       uint32_t guest_limit_h, RtScale scale) noexcept {
  const uint32_t sx = std::max(scale.x, 1u);
  const uint32_t sy = std::max(scale.y, 1u);
  const int32_t x1 = std::clamp(guest_x1, 0, int32_t(guest_limit_w));
  const int32_t y1 = std::clamp(guest_y1, 0, int32_t(guest_limit_h));
  const int32_t x2 = std::clamp(guest_x2, x1, int32_t(guest_limit_w));
  const int32_t y2 = std::clamp(guest_y2, y1, int32_t(guest_limit_h));
  return {
      x1 * int32_t(sx),
      y1 * int32_t(sy),
      uint32_t(x2 - x1) * sx,
      uint32_t(y2 - y1) * sy,
  };
}

struct RenderTarget {
  RenderTargetKey key;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  uint32_t guest_width = 0;
  uint32_t guest_height = 0;
  uint32_t scale_x = 1;
  uint32_t scale_y = 1;
  uint32_t width = 0;
  uint32_t height = 0;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

inline HostRect2D ScaleGuestRectToRenderTarget(const RenderTarget& rt, int32_t guest_x1,
                                               int32_t guest_y1, int32_t guest_x2,
                                               int32_t guest_y2) noexcept {
  return ScaleGuestRectToHost(guest_x1, guest_y1, guest_x2, guest_y2, rt.guest_width,
                              rt.guest_height, {rt.scale_x, rt.scale_y});
}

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
