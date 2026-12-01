// ssx - Native Vulkan render target manager (Milestone M1 part C).
//
// Host color / depth-stencil images standing in for guest EDRAM surfaces
// (docs/native-renderer.md §4.3). Keyed by EDRAM base, pitch, format, MSAA and
// the D3DSurface size. Each key owns its own image; the only EDRAM aliasing emulated is
// resolving an MSAA color surface whose samples were last written through a 1x surface at
// the same EDRAM base (FindNewerColorAlias).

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

// Pixel -> EDRAM sample grid scale of an xenos::MsaaSamples value (2x MSAA stores the two
// samples of a pixel vertically, 4x MSAA as a 2x2 block).
inline constexpr RtScale MsaaSampleScale(uint32_t msaa) noexcept {
  return msaa >= uint32_t(rex::graphics::xenos::MsaaSamples::k4X)   ? RtScale{2u, 2u}
         : msaa == uint32_t(rex::graphics::xenos::MsaaSamples::k2X) ? RtScale{1u, 2u}
                                                                     : RtScale{1u, 1u};
}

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
  // Order of the last host write (rendering begin / clear); 0 = never written.
  uint64_t write_seq = 0;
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

  // Records that `rt` is (about to be) written by rendering or a clear.
  void MarkWritten(RenderTarget& rt) { rt.write_seq = ++write_seq_counter_; }

  // EDRAM aliasing: for an MSAA color target, returns the most recently written 1x color
  // target that shares its EDRAM base and format and whose pixel grid is the MSAA target's
  // sample grid (same EDRAM rows), if it was written after `rt`. SSX renders its HDR scene
  // into a 1x 1120x584 7e3 surface and resolves the same EDRAM through a 4x MSAA 560x292
  // surface as a cheap 2x downsample for the luminance / bloom chain.
  RenderTarget* FindNewerColorAlias(const RenderTarget& rt) const;

  // Layout transitions (outside dynamic rendering).
  void TransitionToAttachment(RenderTarget& rt, VkCommandBuffer cmd);
  void TransitionToTransferSrc(RenderTarget& rt, VkCommandBuffer cmd);

  size_t count() const { return targets_.size(); }
  void LogSummary() const;

 private:
  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  std::unordered_map<RenderTargetKey, std::unique_ptr<RenderTarget>, RenderTargetKey::Hasher>
      targets_;
  uint64_t write_seq_counter_ = 0;
};

}  // namespace ssx::native
