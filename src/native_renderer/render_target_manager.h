// ssx - Native Vulkan render target manager (Milestone M1 part C / M2 aliasing).
//
// Host color / depth-stencil images standing in for guest EDRAM surfaces
// (docs/native-renderer.md §4.3). Keyed by EDRAM base, pitch, format, MSAA and
// the D3DSurface size. Tracks last-written ownership per 80x16-sample EDRAM tile
// (2048 tiles total) and copies overlapping tile contents between aliased host
// render targets on first use after another surface wrote those tiles.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/device.h>

REXCVAR_DECLARE(bool, ssx_native_edram_transfers);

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

struct GuestRect2D {
  int32_t x1 = 0;
  int32_t y1 = 0;
  int32_t x2 = 0;
  int32_t y2 = 0;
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

// EDRAM layout (in 80x16-sample tiles, 5120 bytes each, 2048 tiles total) of a RenderTargetKey.
struct EdramSurfaceLayout {
  uint32_t base_tiles = 0;
  uint32_t pitch_tiles = 0;
  uint32_t tile_rows = 0;
  // Tiles tracked in the 2048-tile EDRAM array. When a guest surface's declared
  // range runs past the end of EDRAM (a 1280x720 depth at base 1440 needs 720
  // tiles but only 608 fit), only the addressable part is tracked; the wrapped
  // tail is reported in `declared_tile_count` and never claimed (see the
  // --ssx_scene_full_res note in docs/native-renderer.md).
  uint32_t tile_count = 0;
  uint32_t declared_tile_count = 0;
  bool clipped_to_edram = false;
  uint32_t tile_width_guest_px = 80;
  uint32_t tile_height_guest_px = 16;
  bool is_64bpp = false;
};

EdramSurfaceLayout ComputeEdramLayout(const RenderTargetKey& key) noexcept;

enum class AliasOp : uint8_t {
  kDrawRead = 0,
  kDrawPossibleOverwrite,
  kClearPartial,
  kResolve,
};

enum class AliasCategory : uint8_t {
  kColor1xToMsaa = 0,
  kColorMsaaTo1x,
  kSameLayoutColorFormat,
  kDepth1xToMsaa,
  kDepthMsaaTo1x,
  kSameLayoutDepthFormat,
  kColorDepthMismatch,
  kDifferentPitch,
  kUnsupportedLayout,
  kCount,
};

// Predicate identifying screen-proportional 2D targets (1280x720, 1120x584, 560x292,
// 280x146, 800x480, 480x270; aspect ~1.67..1.98) while keeping fixed world-space
// and utility targets at 1x (1024x1024, 1024x3072 shadow atlas, 128x128 snow trail,
// 16x16 luminance/utility, square/portrait/tiny targets).
inline bool IsScreenProportionalSize(uint32_t guest_width, uint32_t guest_height) noexcept {
  if (guest_width < 256u || guest_height < 128u || guest_width <= guest_height) {
    return false;
  }
  return guest_width * 10u >= guest_height * 15u && guest_width * 10u <= guest_height * 22u;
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
  EdramSurfaceLayout edram_layout{};
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkImageView depth_only_view = VK_NULL_HANDLE;
  VkImageView stencil_only_view = VK_NULL_HANDLE;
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
  bool stencil_ever_written = false;
  // One-shot note if a clipped surface (declared range past EDRAM) is ever bound
  // as a write attachment, i.e. the guest could be dropping unaddressable tiles.
  bool clipped_write_warned = false;
  // Order of the last host write (rendering begin / clear); 0 = never written.
  uint64_t write_seq = 0;
  // Latest EDRAM write_seq already reflected in this host image per global EDRAM tile.
  std::array<uint64_t, rex::graphics::xenos::kEdramTileCount> synced_tile_seq{};
  // RenderTargetManager::write_seq_counter_ value at which NeedsSync() last found nothing to
  // sync. Tile ownership only changes together with a counter bump (MarkTilesWritten /
  // clears; transfers and resets only clear the need), so an equal counter means "still in
  // sync" without rescanning every tile.
  mutable uint64_t no_sync_seq = UINT64_MAX;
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

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device, uint32_t resolution_scale = 1);
  void Shutdown();
  uint32_t resolution_scale() const noexcept { return resolution_scale_; }
  RtScale GetRenderTargetScale(const RenderTargetKey& key) const noexcept;

  // Returns the render target for `key`, creating it (and recording a clear to
  // zero into `cmd`) if needed. Must be called outside dynamic rendering.
  RenderTarget* GetOrCreate(const RenderTargetKey& key, VkCommandBuffer cmd);
  RenderTarget* Find(const RenderTargetKey& key) const {
    auto it = targets_.find(key);
    return it != targets_.end() ? it->second.get() : nullptr;
  }

  // Returns true if any tile in `rt`'s EDRAM range has a more recent write by another surface.
  bool NeedsSync(const RenderTarget& rt) const noexcept;
  // Returns true if a ClearF rectangle on `rt` requires syncing aliased contents first
  // (partial rect clear, or depth-without-stencil clear when an alias wrote stencil).
  bool NeedsPartialClearSync(const RenderTarget& rt, int32_t gx1, int32_t gy1, int32_t gx2,
                             int32_t gy2, bool clear_depth, bool clear_stencil) const noexcept;

  // Synchronizes any dirty aliased EDRAM tiles into `rt` before rendering, and if `will_write`,
  // claims tile ownership for `rt`. Must be called outside dynamic rendering.
  void PrepareForRender(RenderTarget& rt, bool will_write, bool writes_stencil, AliasOp op,
                        VkCommandBuffer cmd, VkDescriptorPool transient_pool);
  // Claims EDRAM tile ownership when an already-active read-only attachment begins writing.
  void MarkTilesWritten(RenderTarget& rt, bool writes_stencil);

  // Handles EDRAM aliasing before ClearF / post-resolve clear. Full-surface overwrite clears
  // skip host transfer copies and simply claim ownership. Must be called outside dynamic
  // rendering whenever `NeedsPartialClearSync` is true.
  void PrepareForClear(RenderTarget& rt, int32_t gx1, int32_t gy1, int32_t gx2, int32_t gy2,
                       bool clear_depth, bool clear_stencil, bool stencil_nonzero,
                       VkCommandBuffer cmd, VkDescriptorPool transient_pool);

  // Handles EDRAM aliasing before Resolve. For 4x/2x MSAA color resolves whose entire source
  // region was more recently written through a 1x surface of the same base and VkFormat, sets
  // `direct_1x_color_alias_out` so TextureManager can downsample directly in one blit; otherwise
  // copies any newer aliased tiles into `src_rt`. Must be called outside dynamic rendering.
  void PrepareForResolve(RenderTarget& src_rt, int32_t gx1, int32_t gy1, int32_t gx2, int32_t gy2,
                         VkCommandBuffer cmd, VkDescriptorPool transient_pool,
                         RenderTarget*& direct_1x_color_alias_out);

  // Layout transitions (outside dynamic rendering).
  void TransitionToAttachment(RenderTarget& rt, VkCommandBuffer cmd);
  void TransitionToTransferSrc(RenderTarget& rt, VkCommandBuffer cmd);

  size_t count() const { return targets_.size(); }
  uint64_t alias_transfers() const { return alias_transfers_; }
  uint64_t alias_unhandled_warnings() const { return alias_unhandled_warnings_; }
  void LogSummary() const;
  void LogAliasSummary() const;

 private:
  struct EdramTileOwner {
    RenderTarget* writer = nullptr;
    uint64_t write_seq = 0;
  };

  struct AliasPairKey {
    RenderTargetKey src;
    RenderTargetKey dst;
    bool operator==(const AliasPairKey& o) const {
      return src == o.src && dst == o.dst;
    }
    struct Hasher {
      size_t operator()(const AliasPairKey& k) const {
        return size_t(rex::XXHasher<AliasPairKey>{}(k));
      }
    };
  };

  struct AliasPairStats {
    uint64_t count = 0;
    AliasCategory category = AliasCategory::kUnsupportedLayout;
    bool handled = false;
    AliasOp first_op = AliasOp::kDrawRead;
    uint32_t overlap_tiles = 0;
  };

  enum class TransferShaderKind : uint8_t {
    kColor1xTo1x = 0,
    kColorMsaaTo1x,
    kColor1xToMsaa,
    kColorMsaaToMsaa,
    kDepth1xTo1x,
    kDepthMsaaTo1x,
    kDepth1xToMsaa,
    kDepthMsaaToMsaa,
    kStencil1xTo1x,
    kStencilMsaaTo1x,
    kStencil1xToMsaa,
    kStencilMsaaToMsaa,
    kCount,
  };

  struct TransferPipelineKey {
    uint32_t shader_kind = 0;
    uint32_t dst_format = 0;
    uint32_t dst_samples = 1;
    uint32_t sample_mask = 0;

    bool operator==(const TransferPipelineKey& o) const {
      return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
    struct Hasher {
      size_t operator()(const TransferPipelineKey& k) const {
        return size_t(rex::XXHasher<TransferPipelineKey>{}(k));
      }
    };
  };

  bool InitTransferResources();
  void ShutdownTransferResources();
  VkPipeline GetTransferPipeline(const TransferPipelineKey& key);

  void TransitionLayout(RenderTarget& rt, VkImageLayout target, VkCommandBuffer cmd);
  void InsertAttachmentWriteBarrier(RenderTarget& rt, VkCommandBuffer cmd);

  static AliasCategory ClassifyAlias(const RenderTargetKey& src,
                                     const EdramSurfaceLayout& src_layout,
                                     const RenderTargetKey& dst,
                                     const EdramSurfaceLayout& dst_layout) noexcept;
  static bool IsAliasCategoryHandled(AliasCategory cat) noexcept;
  void RecordAliasObservation(const RenderTarget& src, const RenderTarget& dst,
                              AliasCategory cat, bool handled, AliasOp op, uint32_t overlap_tiles);

  void SyncLocalRange(RenderTarget& dst, uint32_t local_start, uint32_t local_end, AliasOp op,
                      VkCommandBuffer cmd, VkDescriptorPool transient_pool);
  void SyncGuestRect(RenderTarget& dst, int32_t gx1, int32_t gy1, int32_t gx2, int32_t gy2,
                     AliasOp op, VkCommandBuffer cmd, VkDescriptorPool transient_pool);
  bool ExecuteTransfer(RenderTarget& src, RenderTarget& dst, uint32_t local_start,
                       uint32_t local_end, VkCommandBuffer cmd, VkDescriptorPool transient_pool);

  bool HasDirtyStencilInRange(const RenderTarget& dst) const noexcept;

  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  uint32_t resolution_scale_ = 1;
  std::unordered_map<RenderTargetKey, std::unique_ptr<RenderTarget>, RenderTargetKey::Hasher>
      targets_;
  uint64_t write_seq_counter_ = 0;
  std::array<EdramTileOwner, rex::graphics::xenos::kEdramTileCount> edram_tiles_{};

  std::unordered_map<AliasPairKey, AliasPairStats, AliasPairKey::Hasher> alias_pairs_;
  uint64_t alias_transfers_ = 0;
  uint64_t alias_unhandled_warnings_ = 0;
  uint64_t alias_clear_overwrites_ = 0;

  // Transfer graphics pipelines.
  bool transfer_ready_ = false;
  VkDescriptorSetLayout transfer_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout transfer_pipeline_layout_ = VK_NULL_HANDLE;
  VkShaderModule transfer_vs_ = VK_NULL_HANDLE;
  std::array<VkShaderModule, size_t(TransferShaderKind::kCount)> transfer_fs_{};
  std::unordered_map<TransferPipelineKey, VkPipeline, TransferPipelineKey::Hasher>
      transfer_pipelines_;
};

}  // namespace ssx::native
