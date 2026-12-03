// ssx - Native Vulkan texture manager (Milestone M1 part B).

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/pipeline/texture/load_shader_info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/vulkan/texture_format_table.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/system/xmemory.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/mem_alloc.h>
#include <rex/ui/vulkan/single_layout_descriptor_set_pool.h>
#include <rex/ui/vulkan/submission_tracker.h>
#include <rex/ui/vulkan/upload_buffer_pool.h>

#include "native_renderer/physical_write_watcher.h"
#include "native_renderer/render_target_manager.h"

REXCVAR_DECLARE(std::string, ssx_native_texture_dump);
REXCVAR_DECLARE(bool, ssx_native_texture_watch);
REXCVAR_DECLARE(bool, ssx_native_texture_stats);
REXCVAR_DECLARE(bool, ssx_native_texture_fetch_diag);

namespace ssx::native {

struct TextureKey {
  uint32_t base_page : 17;                           // Physical 4 KiB page (bits 0..16)
  rex::graphics::xenos::DataDimension dimension : 2;  // 1D / 2DOrStacked / 3D / Cube
  uint32_t width_minus_1 : 13;

  uint32_t height_minus_1 : 13;
  uint32_t tiled : 1;
  uint32_t packed_mips : 1;
  uint32_t mip_page : 17;

  uint32_t depth_or_array_size_minus_1 : 10;
  uint32_t pitch : 9;
  uint32_t mip_max_level : 4;
  rex::graphics::xenos::TextureFormat format : 6;
  rex::graphics::xenos::Endian endianness : 2;
  uint32_t signed_separate : 1;

  uint32_t is_gpu_resident : 1;
  uint32_t is_valid : 1;

  TextureKey() { MakeInvalid(); }
  TextureKey(const TextureKey& other) = default;
  TextureKey& operator=(const TextureKey& other) = default;

  void MakeInvalid() { std::memset(static_cast<void*>(this), 0, sizeof(*this)); }

  struct Hasher {
    size_t operator()(const TextureKey& key) const { return rex::XXHasher<TextureKey>{}(key); }
  };

  bool operator==(const TextureKey& other) const {
    return std::memcmp(this, &other, sizeof(*this)) == 0;
  }
  bool operator!=(const TextureKey& other) const { return !(*this == other); }

  uint32_t GetWidth() const { return width_minus_1 + 1u; }
  uint32_t GetHeight() const { return height_minus_1 + 1u; }
  uint32_t GetDepthOrArraySize() const { return depth_or_array_size_minus_1 + 1u; }

  rex::graphics::texture_util::TextureGuestLayout GetGuestLayout() const {
    return rex::graphics::texture_util::GetGuestTextureLayout(
        dimension, pitch, GetWidth(), GetHeight(), GetDepthOrArraySize(), tiled != 0, format,
        packed_mips != 0, base_page != 0, mip_max_level);
  }
};

struct TextureHandle {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view_unsigned = VK_NULL_HANDLE;
  VkImageView view_signed = VK_NULL_HANDLE;
  VkFormat host_format_unsigned = VK_FORMAT_UNDEFINED;
  VkFormat host_format_signed = VK_FORMAT_UNDEFINED;
  uint32_t host_swizzle = 0;
  uint8_t swizzled_signs = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t scale_x = 1;
  uint32_t scale_y = 1;
  uint32_t depth_or_layers = 0;
  uint32_t mip_levels = 0;
  uint8_t mip_min_level = 0;
  uint8_t mip_max_level = 0;
  rex::graphics::xenos::DataDimension dimension =
      rex::graphics::xenos::DataDimension::k2DOrStacked;
  rex::graphics::xenos::TextureFormat guest_format =
      rex::graphics::xenos::TextureFormat::k_8_8_8_8;
  bool tiled = false;
  bool is_valid = false;
};

class TextureManager {
 public:
  TextureManager() = default;
  ~TextureManager();

  TextureManager(const TextureManager&) = delete;
  TextureManager& operator=(const TextureManager&) = delete;

  // Why a fetch constant could not be turned into a TextureKey. kNotTexture is
  // expected traffic (the shader references a fetch slot that is not bound /
  // holds a vertex fetch constant); all others indicate a texture we failed to
  // decode.
  enum class FetchRejectReason : uint8_t {
    kNotTexture = 0,
    kInvalid1D,
    kInvalid3D,
    kInvalidCube,
    kUnknownFormat,
    kNoPages,
    kZeroPitch,
    kExtentTooLarge,
    kCount,
  };
  static const char* FetchRejectReasonName(FetchRejectReason reason) noexcept;

  // Draw context attached to a fetch rejection for one-shot diagnostics.
  struct FetchDiagContext {
    uint8_t stage = 0;  // 0 = vertex shader, 1 = pixel shader
    uint8_t slot = 0;   // fetch constant / sampler slot
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;
  };

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                  rex::ui::vulkan::VulkanSubmissionTracker* submission_tracker,
                  uint32_t resolution_scale = 1);
  // Registers the shared physical-memory write-watch tracker used to detect CPU writes
  // into cached textures (unless --ssx_native_texture_watch=false).
  void SetMemory(rex::memory::Memory* memory, PhysicalWriteWatcher* watcher = nullptr);
  void Shutdown();
  uint32_t resolution_scale() const noexcept { return resolution_scale_; }
  RtScale GetResolvedTextureScale(const TextureKey& key) const noexcept;

  // Advances the frame counter for per-frame content-hash validation and reclaims
  // completed staging buffers / descriptor sets.
  void BeginFrame();
  void Reclaim(uint64_t completed_submission_index);

  // Reads a 6-dword big-endian Xenos texture fetch constant from:
  //   1) D3DDevice slot array at dev + 1152 + slot * 24 (slots 0..25), or
  //   2) a guest D3DTexture header at tex_addr + 28..48 (applying 0xE0000000 +4 KiB
  //      physical page translation matching sub_823289B8).
  static rex::graphics::xenos::xe_gpu_texture_fetch_t ReadFetchConstantFromDevice(
      uint8_t* base, uint32_t dev, uint32_t slot) noexcept;
  static rex::graphics::xenos::xe_gpu_texture_fetch_t ReadFetchConstantFromD3DTexture(
      uint8_t* base, uint32_t tex_addr) noexcept;

  // Resolves a fetch constant into a cached host VkImage + VkImageViews, uploading
  // and untiling guest memory via compute shaders if missing or invalidated.
  // If external_cmd != VK_NULL_HANDLE, commands are recorded into external_cmd with
  // external_submission for staging lifetime tracking; otherwise an internal
  // upload command buffer is recorded and submitted on queue 0.
  TextureHandle ResolveFetchConstant(
      const rex::graphics::xenos::xe_gpu_texture_fetch_t& fetch,
      VkCommandBuffer external_cmd = VK_NULL_HANDLE, uint64_t external_submission = 0,
      const FetchDiagContext* diag = nullptr);

  // Test mode (--ssx_native_texture_dump): inspects all 26 texture slots on the
  // guest D3DDevice at a draw call, uploads valid textures, and reads back + dumps
  // mip 0 of the first 64 distinct non-empty textures as RGBA8 PNGs.
  void InspectAndDumpBoundTextures(uint8_t* base, uint32_t dev);

  // TODO(M2): Connect rex::memory::Memory::RegisterPhysicalMemoryInvalidationCallback
  // + EnablePhysicalMemoryAccessCallbacks (for CPU-sourced textures only, never live
  // GPU-resident resolve targets) to call InvalidatePhysicalRange automatically on
  // CPU writes instead of relying solely on per-frame content hashing.
  void InvalidatePhysicalRange(uint32_t phys_start, uint32_t length);
  void MarkGpuResident(uint32_t phys_base, bool is_gpu_resident);

  // Called right before upload commands are recorded into an external command
  // buffer (lets the native renderer end dynamic rendering lazily).
  void SetPreRecordHook(std::function<void()> hook) { pre_record_hook_ = std::move(hook); }
  // Resolve copies synchronize the destination texture with the shader stages that sample
  // it (vertex / fragment / compute) instead of ALL_COMMANDS (--ssx_native_pass_merge).
  void SetNarrowResolveBarriers(bool narrow) { narrow_resolve_barriers_ = narrow; }

  // True if the texture described by `fetch` is backed by a GPU-written
  // (resolved) image.
  bool IsGpuResident(const rex::graphics::xenos::xe_gpu_texture_fetch_t& fetch) const;

  // Copies (or MSAA-resolves) a region of a host render target into mip `level`
  // / slice `slice` of the texture described by `fetch`, making it GPU-resident
  // so later draws (and Swap) sample the copy. `src_image` must be in
  // TRANSFER_SRC_OPTIMAL. Returns false if the copy cannot be recorded.
  enum class ResolveFailureReason : uint8_t {
    kCommandBufferFailure = 0,
    kUnsupportedColorRtIndex,
    kMissingSourceRt,
    kSourceRectOutOfBounds,
    kInvalidDestFetch,
    kDestCreateFailed,
    kDestLevelOutOfBounds,
    kDestSliceOutOfBounds,
    kDestRectOutOfBounds,
    kUnsupportedFormat,
    kScratchAllocFailed,
    kCount,
  };

  struct ResolveFailureKey {
    uint32_t reason = 0;
    uint32_t src_is_depth = 0;
    uint32_t src_multisampled = 0;
    uint32_t src_vk_format = 0;
    uint32_t dst_guest_format = 0;
    uint32_t dst_vk_format = 0;
    uint32_t src_width = 0;
    uint32_t src_height = 0;
    uint32_t dst_width = 0;
    uint32_t dst_height = 0;
    uint32_t level = 0;

    bool operator==(const ResolveFailureKey& o) const {
      return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
    struct Hasher {
      size_t operator()(const ResolveFailureKey& k) const {
        return size_t(rex::XXHasher<ResolveFailureKey>{}(k));
      }
    };
  };

  struct ResolveCopyRequest {
    rex::graphics::xenos::xe_gpu_texture_fetch_t fetch{};
    uint32_t level = 0;
    uint32_t slice = 0;
    VkImage src_image = VK_NULL_HANDLE;
    VkFormat src_format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags src_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    bool src_multisampled = false;
    uint32_t src_guest_width = 0;
    uint32_t src_guest_height = 0;
    RtScale src_scale{1u, 1u};
    int32_t guest_src_x = 0;
    int32_t guest_src_y = 0;
    uint32_t guest_width = 0;
    uint32_t guest_height = 0;
    int32_t guest_dst_x = 0;
    int32_t guest_dst_y = 0;
    // EDRAM alias downsample (RenderTargetManager::FindNewerColorAlias): the source image
    // holds the guest rect's MSAA samples as sample_scale-times larger 1x pixels, and
    // sample_select (RB_COPY_CONTROL copy_sample_select, D3DRESOLVE_FRAGMENT* >> 4) picks one
    // sample (0-3) or averages them (4-6; pairs are approximated by the 4-sample average).
    RtScale sample_scale{1u, 1u};
    uint32_t sample_select = 6;
  };

  static const char* ResolveFailureReasonName(ResolveFailureReason reason) noexcept;

  bool RecordResolveCopy(const ResolveCopyRequest& req, VkCommandBuffer cmd, uint64_t submission);
  void RecordResolveFailure(const ResolveFailureKey& key);

  uint64_t resolve_copies() const { return resolve_copies_; }
  uint64_t resolve_failures() const { return resolve_failures_; }

  void LogResolveSummary() const;
  void LogSummary() const;

  // Debug (--ssx_native_resolve_dump): reads back `level` / `slice` of the resolve destination
  // described by `fetch` (its resolve must have been submitted), logs per-channel float
  // min/max/mean and writes a PNG (clamped to [0, 1], alpha forced opaque) into `dir`.
  bool DumpResolvedTexture(const rex::graphics::xenos::xe_gpu_texture_fetch_t& fetch,
                           uint32_t level, uint32_t slice, const std::filesystem::path& dir,
                           const std::string& name);

 private:
  static constexpr uint32_t kGuestTextureSlotCount = 26;
  static constexpr uint32_t kMaxDumpedTextures = 64;
  static constexpr size_t kUploadPoolPageSize = 8u * 1024u * 1024u;
  static constexpr size_t kUploadSlotCount = 4;

  union TextureViewKey {
    uint32_t value = 0;
    struct {
      uint32_t is_signed_separate_view : 1;
      uint32_t host_swizzle : 12;
      uint32_t is_array : 1;
    };
  };

  struct TextureEntry {
    TextureKey key;
    rex::graphics::texture_util::TextureGuestLayout guest_layout{};
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkFormat image_format = VK_FORMAT_UNDEFINED;
    VkFormat format_unsigned = VK_FORMAT_UNDEFINED;
    VkFormat format_signed = VK_FORMAT_UNDEFINED;
    bool supports_transfer_src = false;
    VkImageLayout current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::unordered_map<uint32_t, VkImageView> views;
    // Fingerprint of the last uploaded guest bytes; in watch mode it lets a dirty hit whose
    // content is unchanged (padding / shared watch-block writes / regenerated identical
    // data) skip the redundant re-upload.
    uint64_t content_hash = 0;
    uint64_t last_validated_frame = 0;
    // Write-watch validation: guest pages are armed before upload; the entry is dirty if any of
    // its pages has a write epoch newer than watch_epoch.
    bool watched = false;
    uint32_t watch_epoch = 0;
    uint32_t checked_epoch = 0;  // Global write epoch at the last (clean) dirty scan.
    uint64_t last_usage_submission = 0;
    bool uploaded = false;
    bool invalidated = true;
    bool gpu_resident = false;
    bool resolved_rb_swapped = false;
    uint32_t host_width = 0;
    uint32_t host_height = 0;
    uint8_t scale_x = 1;
    uint8_t scale_y = 1;
    uint64_t last_dump_attempt_hash = 0;
    bool dump_attempted = false;
  };

  struct UploadCommandSlot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t submission_index = 0;
  };

  struct PendingDescFree {
    size_t pool_index = 0;
    uint64_t submission_index = 0;
  };

  struct DeferredDestroyBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint64_t submission_index = 0;
  };

  struct DeferredDestroyImage {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
    uint64_t submission_index = 0;
  };

  bool InitHostFormatTable();
  bool InitLoadPipelines();
  void DestroyEntryResources(TextureEntry& entry);

  bool BuildTextureKey(const rex::graphics::xenos::xe_gpu_texture_fetch_t& fetch,
                       TextureKey& key_out, uint8_t& swizzled_signs_out,
                       FetchRejectReason* reject_reason_out = nullptr,
                       uint8_t* mip_min_level_out = nullptr) const;
  // Called with stats_mutex_ held. Counts the rejection and, with
  // --ssx_native_texture_fetch_diag, logs the first occurrence of each distinct
  // raw fetch constant (capped at kMaxFetchDiagSamples).
  void RecordFetchRejectLocked(const rex::graphics::xenos::xe_gpu_texture_fetch_t& fetch,
                               FetchRejectReason reason, const FetchDiagContext* diag);
  const rex::graphics::vulkan::TextureHostFormatPair& GetHostFormatPair(
      const TextureKey& key) const;
  bool IsSignedVersionSeparateForFormat(const TextureKey& key) const;

  TextureEntry* FindOrCreateEntry(const TextureKey& key, RtScale desired_scale = {1u, 1u},
                                  bool exact_scale = false);
  VkImageView GetOrCreateView(TextureEntry& entry, bool is_signed, uint32_t host_swizzle,
                              bool is_array);

  uint64_t ComputeContentFingerprint(const TextureEntry& entry) const;

  // Write-watch (CPU-write invalidation) helpers.
  void ArmEntry(TextureEntry& entry);
  bool IsEntryDirty(TextureEntry& entry);
  void LogPerfStats();

  bool EnsureScratchBuffer(VkDeviceSize required_bytes);
  bool EnsureReadbackBuffer(VkDeviceSize required_bytes);
  bool AcquireSourceUploadBuffer(uint64_t submission_index, const void* src_bytes,
                                 size_t copy_bytes, size_t aligned_range_bytes,
                                 size_t offset_alignment, VkBuffer& buffer_out,
                                 VkDeviceSize& offset_out);

  bool UploadTextureData(TextureEntry& entry, VkCommandBuffer external_cmd,
                         uint64_t external_submission);
  bool RecordUploadCommands(TextureEntry& entry, VkCommandBuffer cmd, uint64_t submission_index,
                            std::vector<size_t>& allocated_desc_sets_out);

  // Copies `level` / `layer` / depth slice `z` (w x h host texels) of `entry` into the readback
  // buffer and waits for it; copy_bytes_out is the number of valid bytes at readback_mapped_.
  bool ReadbackEntryLevel(TextureEntry& entry, uint32_t level, uint32_t layer, int32_t z,
                          uint32_t w, uint32_t h, size_t& copy_bytes_out);
  bool DumpTextureMip0ToPng(TextureEntry& entry, uint32_t host_swizzle);

  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  rex::ui::vulkan::VulkanSubmissionTracker* submission_tracker_ = nullptr;
  rex::memory::Memory* memory_ = nullptr;
  bool initialized_ = false;
  uint32_t resolution_scale_ = 1;

  static constexpr uint32_t kPhysicalMemBytes = 0x20000000u;
  static constexpr uint32_t kPhysicalPages = kPhysicalMemBytes >> 12;

  // Shared 2-level write watcher (owned by NativeRenderer).
  PhysicalWriteWatcher* watcher_ = nullptr;
  bool use_texture_watch_ = false;

  // Per-second perf counters (render thread only).
  uint64_t prev_watcher_callbacks_ = 0;
  uint64_t prev_watcher_callback_pages_ = 0;
  uint64_t prev_watcher_scans_ = 0;
  mutable uint64_t stat_hash_calls_ = 0;
  mutable uint64_t stat_hash_bytes_ = 0;
  uint64_t stat_hash_ns_ = 0;
  uint64_t stat_dirty_uploads_ = 0;
  uint64_t stat_identical_skips_ = 0;
  uint32_t stat_dirty_log_budget_ = 60;
  uint64_t stat_upload_ns_ = 0;
  uint64_t stat_uploads_ = 0;
  uint64_t stat_arm_calls_ = 0;
  uint64_t stat_scans_ = 0;
  uint64_t stat_frames_ = 0;
  uint64_t stat_last_log_ns_ = 0;
  // First/last dirty guest pages found by the latest IsEntryDirty scan (for the stats log).
  uint32_t last_dirty_first_page_ = UINT32_MAX;
  uint32_t last_dirty_last_page_ = UINT32_MAX;
  uint32_t last_dirty_page_count_ = 0;
  bool last_dirty_is_mips_ = false;
  // One-time extent sanity check warning.
  bool extent_warning_logged_ = false;

  VmaAllocator vma_allocator_ = VK_NULL_HANDLE;
  std::unique_ptr<rex::ui::vulkan::VulkanUploadBufferPool> upload_buffer_pool_;

  std::array<rex::graphics::vulkan::TextureHostFormatPair, 64> host_formats_{};

  VkDescriptorSetLayout load_ssbo_desc_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout load_pipeline_layout_ = VK_NULL_HANDLE;
  std::unique_ptr<rex::ui::vulkan::SingleLayoutDescriptorSetPool> load_desc_pool_;
  std::array<VkPipeline, rex::graphics::texture_load::kLoadShaderCount> load_pipelines_{};

  VkBuffer scratch_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory scratch_buffer_memory_ = VK_NULL_HANDLE;
  VkDeviceSize scratch_buffer_size_ = 0;

  VkBuffer readback_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory readback_buffer_memory_ = VK_NULL_HANDLE;
  uint32_t readback_buffer_memory_type_ = UINT32_MAX;
  VkDeviceSize readback_buffer_size_ = 0;
  void* readback_mapped_ = nullptr;

  std::array<UploadCommandSlot, kUploadSlotCount> upload_slots_{};
  size_t next_upload_slot_ = 0;

  std::deque<PendingDescFree> pending_desc_frees_;
  std::deque<DeferredDestroyBuffer> deferred_destroy_buffers_;
  std::deque<DeferredDestroyImage> deferred_destroy_images_;

  std::unordered_map<TextureKey, TextureEntry, TextureKey::Hasher> textures_;

  // Direct-mapped cache of recent ResolveFetchConstant results keyed by the raw fetch
  // constant. The fetch -> TextureKey mapping is pure and entries live until shutdown, so
  // a hit only has to re-check the entry state that the full path would act on.
  struct FastResolveEntry {
    std::array<uint32_t, 6> dwords{};
    TextureEntry* entry = nullptr;
    TextureHandle handle{};
    bool gpu_resident = false;
    bool resolved_rb_swapped = false;
  };
  static constexpr uint32_t kFastResolveCacheSize = 1024;
  std::array<FastResolveEntry, kFastResolveCacheSize> fast_resolve_{};
  uint64_t total_fast_hits_ = 0;
  uint64_t current_frame_ = 1;

  std::function<void()> pre_record_hook_;
  bool narrow_resolve_barriers_ = false;
  uint64_t resolve_copies_ = 0;
  uint64_t resolve_failures_ = 0;
  std::array<uint64_t, size_t(ResolveFailureReason::kCount)> resolve_failures_by_reason_{};
  std::unordered_map<ResolveFailureKey, uint64_t, ResolveFailureKey::Hasher>
      resolve_failure_signatures_;

  bool dump_enabled_ = false;
  // Any readback path (texture dump or resolve dump) needs TRANSFER_SRC on the images it
  // reads, so image creation must know about it up front.
  bool readback_enabled_ = false;
  bool dump_dir_created_ = false;
  std::filesystem::path dump_dir_;
  std::unordered_set<TextureKey, TextureKey::Hasher> dumped_keys_;
  uint32_t dumped_png_count_ = 0;

  mutable std::mutex stats_mutex_;
  std::array<uint64_t, 64> distinct_by_format_{};
  std::array<uint64_t, 64> uploads_by_format_{};
  uint64_t total_resolve_calls_ = 0;
  uint64_t total_cache_hits_ = 0;
  uint64_t total_reuploads_hash_changed_ = 0;
  uint64_t total_identical_skips_ = 0;
  uint64_t total_upload_failures_ = 0;
  // kTexture fetch constants whose fields are invalid (genuine decode failures,
  // not merely unbound slots).
  uint64_t total_invalid_fetch_ = 0;
  // Fetch constants whose type is not kTexture (unbound D3D texture stage,
  // invalid texture fetch constant, or a slot reused for vertex fetch data).
  // These are bound to the null texture like the SDK xenos texture cache does
  // and are not errors.
  uint64_t total_unbound_fetch_ = 0;
  std::array<uint64_t, size_t(FetchRejectReason::kCount)> fetch_reject_reasons_{};
  struct FetchDiagSample {
    std::array<uint32_t, 6> dwords{};
    uint64_t count = 0;
    FetchRejectReason reason = FetchRejectReason::kNotTexture;
    uint8_t stage = 0;
    uint8_t slot = 0;
    uint64_t vs_hash = 0;
    uint64_t ps_hash = 0;
    // Decoded fetch fields (union members are read only after dimension checks).
    uint8_t type = 0;
    uint8_t dimension = 0;
    uint8_t format = 0;
    uint8_t endianness = 0;
    uint8_t tiled = 0;
    uint8_t packed_mips = 0;
    uint8_t stacked = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
    uint32_t pitch = 0;
    uint32_t base_page = 0;
    uint32_t mip_page = 0;
    uint32_t mip_min_level = 0;
    uint32_t mip_max_level = 0;
  };
  static constexpr size_t kMaxFetchDiagSamples = 64;
  std::vector<FetchDiagSample> fetch_diag_samples_;
  uint64_t fetch_diag_dropped_ = 0;
  uint64_t dump_skipped_all_zero_ = 0;
  uint64_t dump_readback_failures_ = 0;
};

}  // namespace ssx::native
