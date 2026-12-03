// ssx - Native Vulkan D3D9 HLE renderer.
//
// M0: host fence timeline, VBlank pacing, presenter output.
// M1 part C: guest draws / clears / resolves recorded as real Vulkan commands
// (dynamic rendering), frontbuffer resolve presented through VulkanPresenter.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/system/xmemory.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/submission_tracker.h>

#include "native_renderer/buffer_manager.h"
#include "native_renderer/perf_stats.h"
#include "native_renderer/physical_write_watcher.h"
#include "native_renderer/pipeline_cache.h"
#include "native_renderer/render_target_manager.h"
#include "native_renderer/shader_manager.h"
#include "native_renderer/state_decoder.h"
#include "native_renderer/texture_manager.h"

REXCVAR_DECLARE(int32_t, ssx_native_draw_log_frames);
REXCVAR_DECLARE(int32_t, ssx_native_draw_log_start_seconds);
REXCVAR_DECLARE(int32_t, ssx_native_draw_log_stride);
REXCVAR_DECLARE(bool, ssx_native_predication_diag);
REXCVAR_DECLARE(std::string, ssx_native_resolve_dump);
REXCVAR_DECLARE(bool, ssx_native_draws);
REXCVAR_DECLARE(bool, ssx_native_perf_stats);
REXCVAR_DECLARE(bool, ssx_native_pass_merge);
REXCVAR_DECLARE(bool, ssx_native_debug_tiny_viewport);
REXCVAR_DECLARE(bool, ssx_native_debug_null_ps);
REXCVAR_DECLARE(int32_t, ssx_native_anisotropic_override);
REXCVAR_DECLARE(int32_t, ssx_resolution_scale);
REXCVAR_DECLARE(std::string, ssx_resolution);

namespace ssx::native {

class NativeRenderer {
 public:
  static NativeRenderer& Get();

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                  rex::ui::vulkan::VulkanPresenter* presenter);
  void SetMemory(rex::memory::Memory* memory);
  void Shutdown();
  // Persistent shader cache (shader_storage.h): called by NativeGraphicsSystem's
  // InitializeShaderStorage before the guest's main thread starts.
  void InitializeShaderStorage(const std::filesystem::path& cache_root);
  // Logs the guest-thread creation summary and stops / saves the shader cache (once). The
  // window close path hard-exits the process, so SsxApp calls this before closing.
  void FlushForExit();

  // Device creation hook callback (captures HAL D3DDevice* and initial fence state).
  void OnCreateDevice(uint8_t* base, uint32_t device_addr);
  uint32_t device_addr() const noexcept {
    return device_addr_.load(std::memory_order_acquire);
  }

  // Frame end: presents the frontbuffer resolve (or the M0 clear color when no
  // frontbuffer was resolved), submits the frame and advances the fence timeline.
  void Swap(uint8_t* base, uint32_t dev, uint32_t frontbuffer);

  // Host fence timeline (replaces Xenos CP writeback fences).
  uint32_t InsertFence(uint8_t* base, uint32_t dev);
  uint32_t GetCurrentFence(uint8_t* base);
  uint32_t IsFencePending(uint8_t* base, uint32_t fence);
  void BlockOnFence(uint8_t* base, uint32_t fence);
  void BlockUntilIdle(uint8_t* base, uint32_t dev);

  // CPU worker <-> render thread async resource synchronization.
  uint64_t BlockOnAsyncResources(uint32_t flags);
  void SignalAsyncResources(uint64_t token);

  // Float shader constant shadow banks (256 vec4 VS + 256 vec4 PS).
  void SetVertexShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                                uint32_t vec4_count);
  void SetPixelShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                               uint32_t vec4_count);
  // Flushes dirty blocks written by inline D3DDevice_Set*ShaderConstantF macros
  // (dev + 0 / dev + 8 bitmasks) into vs_float_consts_ / ps_float_consts_.
  void SyncDirtyFloatConstants(uint8_t* base, uint32_t dev);

  // --- M1 part C: draws, clears, resolves -----------------------------------
  // DrawIndexedVertices (0x823358A0): r4 prim, r5 base vertex, r6 start index, r7 index count.
  void DrawIndexed(uint8_t* base, uint32_t dev, uint32_t prim, int32_t base_vertex,
                   uint32_t start_index, uint32_t index_count);
  // DrawVertices (0x82335488): r4 prim, r5 start vertex, r6 vertex count.
  void DrawAuto(uint8_t* base, uint32_t dev, uint32_t prim, uint32_t start_vertex,
                uint32_t vertex_count);
  // DrawVerticesUP (0x82334E60): r4 prim, r5 vertex count, r6 data, r7 stride.
  void DrawUP(uint8_t* base, uint32_t dev, uint32_t prim, uint32_t vertex_count,
              uint32_t data_addr, uint32_t stride);
  // ClearF (0x82334860): r4 flags, r5 pRect, r6 pColor (float4), f1 Z, r8 stencil.
  void ClearF(uint8_t* base, uint32_t dev, uint32_t flags, uint32_t rect_addr,
              uint32_t color_addr, float z, uint32_t stencil);
  // Resolve (0x823418A8): r4 flags, r5 pSrcRect, r6 pDestTexture, r7 pDestPoint,
  // r8 level, r9 slice, r10 pClearColor, f1 clearZ, *(r1+92) clearStencil.
  void Resolve(uint8_t* base, uint32_t dev, uint32_t flags, uint32_t src_rect_addr,
               uint32_t dest_texture, uint32_t dest_point_addr, uint32_t level, uint32_t slice,
               uint32_t clear_color_addr, float clear_z, uint32_t clear_stencil);
  // VB/IB lock notification (refreshes de-duplicated vertex uploads).
  void NotifyGuestBufferWrite() noexcept;

  // Risk R8: track and log SetPredication r4 values.
  void OnSetPredication(uint8_t* base, uint32_t dev, uint32_t predication_select,
                        uint32_t caller_lr);

  // Dead-path trap reporting (tiling, zpass, queries, stateblocks, cmdbufs, memexport).
  void RecordDeadPathTrap(const char* name, uint32_t func_addr, uint32_t caller_lr);

  // Pre-M1 SPIR-V shader translation smoke test (--ssx_native_shader_test).
  void OnCreateShaderForTest(bool is_pixel, uint8_t* base, uint32_t func_addr);
  ShaderTestSnapshot GetShaderTestSnapshot() const;

  // M1 part B texture manager / dump test mode (--ssx_native_texture_dump).
  void OnDrawForTextureDump(uint8_t* base, uint32_t dev);

  uint64_t swap_count() const noexcept { return swap_count_.load(std::memory_order_relaxed); }
  uint64_t dead_path_hits() const noexcept {
    return dead_path_hits_.load(std::memory_order_relaxed);
  }

  void LogSummary() const;

 private:
  NativeRenderer() = default;
  ~NativeRenderer() = default;
  NativeRenderer(const NativeRenderer&) = delete;
  NativeRenderer& operator=(const NativeRenderer&) = delete;

  static constexpr uint32_t kSubmissionSlotCount = 4;
  static constexpr VkDeviceSize kRingSlotSize = 16ull * 1024ull * 1024ull;
  static constexpr uint32_t kDrawShaderCacheSize = 512u;
  static constexpr uint32_t kTexSetCacheSize = 4096u;

  struct SubmissionSlot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t submission_index = 0;
    VkDescriptorPool transient_pool = VK_NULL_HANDLE;
    VkDescriptorSet shared_memory_set = VK_NULL_HANDLE;
    VkDescriptorSet constants_set = VK_NULL_HANDLE;
  };

  struct NullImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };

  enum class DrawKind { kIndexed, kAuto, kUP };
  struct DrawRequest {
    uint8_t* base = nullptr;
    uint32_t dev = 0;
    DrawKind kind = DrawKind::kAuto;
    rex::graphics::xenos::PrimitiveType prim = rex::graphics::xenos::PrimitiveType::kNone;
    int32_t base_vertex = 0;
    uint32_t start = 0;
    uint32_t count = 0;
    uint32_t up_data = 0;
    uint32_t up_stride = 0;
  };
  enum class DrawResult { kDone, kSkipped, kOutOfSpace, kFailed };

  // Constant-buffer upload with de-duplication against the previous draw.
  struct ConstantUploadCache {
    std::array<uint8_t, 768> last_bytes{};
    size_t last_size = 0;
    VkDeviceSize last_offset = 0;
    bool valid = false;
  };

  struct VFetchSpec {
    uint8_t fetch_constant = 0;
    bool range_boundable = false;
    int64_t min_stride_words = 0;
    int64_t max_stride_words = 0;
    int64_t min_offset_words = 0;
    int64_t max_offset_words = 0;
  };

  struct FloatCopySpan {
    uint16_t src_reg = 0;
    uint16_t dst_pos = 0;
    uint16_t reg_count = 0;
  };

  struct PackedLiteralOverride {
    uint16_t dst_pos = 0;
    std::array<float, 4> value{};
  };

  struct FloatPackPlan {
    bool dynamic_addressing = false;
    uint32_t packed_count = 0;
    std::array<uint64_t, 4> used_mask{};
    std::vector<FloatCopySpan> spans;
    std::vector<PackedLiteralOverride> literals;
  };

  struct DrawShaderCacheKey {
    uint64_t registry_gen = 0;
    uint64_t strides_lo = 0;
    uint64_t strides_hi = 0;
    uint32_t vs_addr = 0;
    uint32_t ps_addr = 0;
    uint32_t vdecl_addr = 0;
    uint32_t state_bits = 0;

    bool operator==(const DrawShaderCacheKey& o) const noexcept {
      return registry_gen == o.registry_gen && strides_lo == o.strides_lo &&
             strides_hi == o.strides_hi && vs_addr == o.vs_addr && ps_addr == o.ps_addr &&
             vdecl_addr == o.vdecl_addr && state_bits == o.state_bits;
    }
    uint64_t Hash() const noexcept {
      uint64_t h = registry_gen ^ (strides_lo * 0x9E3779B97F4A7C15ull) ^
                   (strides_hi * 0xBF58476D1CE4E5B9ull);
      h ^= (uint64_t(vs_addr) << 32) | uint64_t(ps_addr);
      h *= 0x94D049BB133111EBull;
      h ^= (uint64_t(vdecl_addr) << 32) | uint64_t(state_bits);
      h ^= h >> 30;
      return h;
    }
  };

  struct DrawShaderEntry {
    DrawShaderCacheKey key{};
    uint64_t plan_id = 0;
    bool valid = false;
    TranslatedShader vs{};
    TranslatedShader ps{};
    const PipelineLayoutEntry* layout = nullptr;
    uint16_t vs_module_id = 0;
    uint16_t ps_module_id = 0;
    std::vector<VFetchSpec> vfetch_specs;
    FloatPackPlan vs_float_plan;
    FloatPackPlan ps_float_plan;
  };

  struct FloatBankUploadCache {
    uint64_t plan_id = 0;
    uint64_t submission = 0;
    uint32_t offset = 0;
    uint32_t byte_size = 0;
  };

  struct TexSetCacheEntry {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    uint32_t gen = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
  };

  bool UploadConstantLocked(ConstantUploadCache& cache, const void* data, size_t size,
                            uint32_t& offset_out);
  uint32_t ResolveDeviceAddr(uint8_t* base, uint32_t explicit_dev) const noexcept;
  void WriteGuestFenceStateLocked(uint8_t* base, uint32_t dev) noexcept;
  void RefreshCompletedFencesLocked(uint8_t* base, uint32_t dev);
  // Submits the open command buffer if any (or an empty fence-signalling batch).
  bool SubmitEmptyFenceSignalLocked();
  void AwaitPendingAsyncResources();

  // Command buffer / submission management.
  bool CreateSubmissionResources();
  bool CreateNullImages();
  bool CreatePresentPipeline();
  bool BeginCommandsLocked();
  bool SubmitLocked();
  // A clear whose render pass has not been begun yet (--ssx_native_pass_merge). The next
  // pass begin folds it in (LOAD_OP_CLEAR when it covers the whole attachment, else an
  // in-pass vkCmdClearAttachments); anything else that ends the pass first begins the
  // clear's own pass (EndRenderingLocked), so the command order stays the same.
  struct PendingClear {
    bool valid = false;
    RenderTarget* color = nullptr;  // attachments of the clear's own pass
    RenderTarget* depth = nullptr;
    bool clear_color = false;
    bool clear_depth = false;
    bool clear_stencil = false;
    bool stencil_written = false;  // stencil cleared to a non-zero value
    VkClearColorValue color_value{};
    VkClearDepthStencilValue ds_value{};
    VkRect2D rect{};  // host pixels, inside the clear pass's render area
  };
  // Ends the active render pass (if a clear is pending, its pass is begun and ended
  // first). `reason` is only used for --ssx_native_perf_stats.
  void EndRenderingLocked(PassEnd reason = PassEnd::kOther);
  bool BeginRenderingLocked(RenderTarget* color, bool color_written, AliasOp color_op,
                            RenderTarget* depth, bool depth_written, bool stencil_written);
  bool BeginRenderingCoreLocked(RenderTarget* color, bool color_written, AliasOp color_op,
                                RenderTarget* depth, bool depth_written, bool stencil_written,
                                const PendingClear* clears);
  // Pass merge: if the active (or pending clear) pass has every attachment in
  // (color, depth) plus others that need no EDRAM sync and its render area covers the
  // needed targets, widens (color, depth) to that pass's attachments and returns true.
  bool WidenToCurrentPassLocked(RenderTarget*& color, RenderTarget*& depth) const;
  bool CanFoldPendingClearLocked(RenderTarget* color, RenderTarget* depth) const;
  PassEnd ClassifyPassEndLocked(RenderTarget* color, RenderTarget* depth,
                                RenderTarget* pass_color, RenderTarget* pass_depth) const;
  // Clears the guest rect of the given targets (ClearF and the resolve clear flags).
  void ClearTargetsLocked(RenderTarget* color_rt, RenderTarget* depth_rt, bool clear_color,
                          bool clear_depth, bool clear_stencil, int32_t gx1, int32_t gy1,
                          int32_t gx2, int32_t gy2, const VkClearColorValue& color_value,
                          float z, uint32_t stencil, uint32_t log_flags);
  void InvalidateConstantCachesLocked();
  void AttachMemoryLocked(rex::memory::Memory* memory);
  const DrawShaderEntry* ResolveCachedDrawShadersLocked(
      uint8_t* base, uint32_t dev, rex::graphics::xenos::PrimitiveType prim,
      std::optional<uint8_t> override_stride, const rex::graphics::RegisterFile& regs,
      uint32_t draw_scale_x, uint32_t draw_scale_y);

  // Draw path.
  // enter_ns: PerfNowNs() before gpu_mutex_ was taken (0 when perf stats are off).
  void ExecuteDrawLocked(const DrawRequest& req, uint64_t enter_ns);
  DrawResult TryDrawLocked(const DrawRequest& req, uint32_t dev);
  bool GetBoundRenderTargetsLocked(uint8_t* base, uint32_t dev, bool need_color, bool need_depth,
                                   RenderTarget*& color_out, RenderTarget*& depth_out);
  bool PresentLocked(rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext& context,
                     uint32_t width, uint32_t height, const TextureHandle* frontbuffer);
  bool ShouldLogDrawsLocked() const;
  // Logs and resets the --ssx_native_perf_stats window once a second (called from Swap).
  void PerfReportLocked();

  mutable std::mutex gpu_mutex_;
  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  rex::ui::vulkan::VulkanPresenter* presenter_ = nullptr;
  std::unique_ptr<rex::ui::vulkan::VulkanSubmissionTracker> submission_tracker_;
  rex::memory::Memory* memory_ = nullptr;
  PhysicalWriteWatcher write_watcher_;
  std::unique_ptr<TextureManager> texture_manager_;
  std::unique_ptr<BufferManager> buffer_manager_;
  std::unique_ptr<RenderTargetManager> render_target_manager_;
  std::unique_ptr<PipelineCache> pipeline_cache_;
  std::unique_ptr<StateDecoder> state_decoder_;
  bool initialized_ = false;
  bool draws_supported_ = false;
  int32_t aniso_override_ = 3;
  uint32_t render_scale_ = 1;
  uint32_t present_override_w_ = 0;
  uint32_t present_override_h_ = 0;

  std::array<SubmissionSlot, kSubmissionSlotCount> slots_{};
  uint32_t current_slot_ = 0;
  bool cmd_open_ = false;
  uint64_t open_submission_ = 0;
  uint64_t completed_submission_ = 0;
  VkDescriptorPool persistent_pool_ = VK_NULL_HANDLE;

  // Dynamic rendering state.
  bool rendering_active_ = false;
  RenderTarget* active_color_ = nullptr;
  RenderTarget* active_depth_ = nullptr;
  bool active_color_written_ = false;
  bool active_depth_written_ = false;
  VkRect2D render_area_{};
  PendingClear pending_clear_;
  // --ssx_native_pass_merge (read at initialization).
  bool pass_merge_ = true;
  // --ssx_native_debug_tiny_viewport (diagnostic): 1x1 scissor on every draw.
  bool debug_tiny_viewport_ = false;
  // Draws recorded in the active render pass (--ssx_native_gpu_timing pass labels).
  uint32_t current_pass_draws_ = 0;

  // Graphics state recorded since the last vkCmdBeginRendering of a draw pass, so
  // consecutive draws in one pass skip redundant binds / dynamic state.
  struct RecordedDrawState {
    bool valid = false;
    bool shared_memory_bound = false;
    bool constants_bound = false;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout textures_vertex_layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout textures_pixel_layout = VK_NULL_HANDLE;
    std::array<uint32_t, rex::graphics::SpirvShaderTranslator::kConstantBufferCount>
        dynamic_offsets{};
    std::array<VkDescriptorSet, 2> texture_sets{};
    VkViewport viewport{};
    VkRect2D scissor{};
    float depth_bias[2] = {};
    float blend_constants[4] = {};
    uint32_t stencil[6] = {};  // ref, compare mask, write mask (front, back)
  };
  RecordedDrawState recorded_;
  VkBuffer bound_index_buffer_ = VK_NULL_HANDLE;
  VkIndexType bound_index_type_ = VK_INDEX_TYPE_MAX_ENUM;
  std::array<TexSetCacheEntry, kTexSetCacheSize> tex_set_cache_{};
  uint32_t tex_set_cache_gen_ = 1;

  std::array<DrawShaderEntry, kDrawShaderCacheSize> draw_shader_cache_{};
  uint64_t next_draw_plan_id_ = 1;

  RenderTargetKey last_color_rt_key_{};
  RenderTarget* last_color_rt_ = nullptr;
  RenderTargetKey last_depth_rt_key_{};
  RenderTarget* last_depth_rt_ = nullptr;

  // Null images bound for missing textures.
  NullImage null_2d_array_;
  NullImage null_3d_;
  NullImage null_cube_;
  bool null_images_initialized_ = false;

  // Present compute pipeline.
  VkDescriptorSetLayout present_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout present_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipeline present_pipeline_ = VK_NULL_HANDLE;
  VkSampler present_sampler_ = VK_NULL_HANDLE;

  std::array<ConstantUploadCache, rex::graphics::SpirvShaderTranslator::kConstantBufferCount>
      constant_caches_{};
  VkDeviceSize uniform_alignment_ = 256;

  std::atomic<uint32_t> device_addr_{0};
  uint32_t current_fence_ = 2;
  uint32_t last_inserted_fence_ = 1;
  uint32_t retired_fence_ = 1;
  std::deque<std::pair<uint32_t, uint64_t>> pending_fences_;

  std::mutex async_mutex_;
  std::condition_variable async_cv_;
  uint64_t next_async_token_ = 1;
  std::unordered_set<uint64_t> pending_async_tokens_;

  std::array<std::array<float, 4>, 256> vs_float_consts_{};
  std::array<std::array<float, 4>, 256> ps_float_consts_{};
  std::array<uint64_t, 4> vs_float_dirty_{};
  std::array<uint64_t, 4> ps_float_dirty_{};
  std::array<FloatBankUploadCache, 2> last_float_upload_{};
  std::atomic<uint64_t> inline_vs_const_syncs_{0};
  std::atomic<uint64_t> inline_ps_const_syncs_{0};

  // Draw statistics (guarded by gpu_mutex_).
  struct DrawStats {
    uint64_t draws_total = 0;
    uint64_t draws_done = 0;
    uint64_t draws_no_shader = 0;
    uint64_t draws_no_rasterization = 0;
    // No color, depth or stencil writes and no visibility query (--ssx_native_pass_merge).
    uint64_t draws_no_effect = 0;
    uint64_t draws_unsupported_prim = 0;
    uint64_t draws_failed = 0;
    uint64_t draws_out_of_space = 0;
    uint64_t clears = 0;
    uint64_t resolves = 0;
    uint64_t resolves_failed = 0;
    uint64_t submissions = 0;
    uint64_t presents_frontbuffer = 0;
    uint64_t presents_fallback = 0;
    std::array<uint64_t, 32> prim_counts{};
    // Draws by host VkPrimitiveTopology (after fan / line-loop / quad-list
    // conversion) and primitive restart usage.
    std::array<uint64_t, 32> host_topology_counts{};
    uint64_t restart_draws = 0;
    uint64_t reset_index_seen_draws = 0;
  };
  DrawStats stats_;

  // --ssx_native_perf_stats (cached at Initialize).
  bool perf_on_ = false;
  // --ssx_native_gpu_timing report window (independent of perf_on_).
  uint64_t gpu_report_start_ns_ = 0;
  PerfCounters perf_;
  uint64_t perf_window_start_ns_ = 0;
  uint64_t perf_last_submissions_ = 0;
  uint64_t perf_last_ring_bytes_ = 0;
  uint64_t perf_last_dedup_hits_ = 0;
  uint64_t perf_last_write_gen_ = 0;
  uint64_t perf_last_vb_hits_ = 0;
  uint64_t perf_last_vb_lookups_ = 0;
  uint64_t perf_last_ib_hits_ = 0;
  uint64_t perf_last_ib_lookups_ = 0;
  // Swap-to-swap frame times (perf window and whole run) and guest-thread shader /
  // pipeline creation deltas per perf window and per frame (hitch log).
  uint64_t perf_last_swap_ns_ = 0;
  uint64_t perf_worst_frame_ns_ = 0;
  uint64_t perf_slow_frames_ = 0;
  uint64_t run_worst_frame_ns_ = 0;
  uint64_t run_slow_frames_ = 0;
  uint64_t run_hitch_frames_ = 0;
  GuestCreationSnapshot perf_last_creation_{};
  GuestCreationSnapshot frame_last_creation_{};
  std::atomic<bool> exit_flushed_{false};
  uint64_t frame_draws_ = 0;
  uint64_t frame_index_ = 0;
  // Draw-log window start (--ssx_native_draw_log_start_seconds); UINT64_MAX until reached.
  uint64_t log_start_frame_ = UINT64_MAX;
  std::chrono::steady_clock::time_point log_clock_start_{};
  bool log_clock_started_ = false;
  uint32_t resolve_dump_seq_ = 0;
  std::unordered_set<uint64_t> warned_keys_;

  mutable std::mutex diag_mutex_;
  std::unordered_map<uint32_t, uint64_t> predication_r4_counts_;
  // Key = (r4 << 32) | caller LR, to show which call sites use which value.
  std::unordered_map<uint64_t, uint64_t> predication_r4_lr_counts_;
  std::unordered_set<uint64_t> predication_logged_pairs_;
  std::unordered_set<uint32_t> warned_dead_paths_;
  std::atomic<uint64_t> dead_path_hits_{0};
  std::atomic<uint64_t> swap_count_{0};
};

}  // namespace ssx::native
