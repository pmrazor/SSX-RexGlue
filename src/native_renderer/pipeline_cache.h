// ssx - Native Vulkan pipeline cache (M4: compact 24B PipelineKey, uint32 SamplerKey, fast caches).
//
// Descriptor set / pipeline layouts matching SpirvShaderTranslator's fixed
// binding model (set 0 = xe_shared_memory SSBO array, set 1 = 5 constant UBOs,
// set 2 / 3 = VS / PS sampled images followed by samplers), graphics pipelines
// for dynamic rendering keyed by a 24-byte bitpacked key, shader modules and samplers.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/device.h>

namespace ssx::native {

struct PipelineLayoutEntry {
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkDescriptorSetLayout textures_vertex = VK_NULL_HANDLE;
  VkDescriptorSetLayout textures_pixel = VK_NULL_HANDLE;
  uint16_t id = 0;
};

// Bitpacked 24-byte graphics pipeline state key using 16-bit shader/layout IDs
// so equality is three uint64 comparisons and hashing needs no XXH3 call.
struct PipelineKey {
  uint64_t w0 = 0;
  uint64_t w1 = 0;
  uint64_t w2 = 0;

  // w0 layout (64 bits):
  //   [0..15]  vs_module_id (16)
  //   [16..31] ps_module_id (16)
  //   [32..47] layout_id (16)
  //   [48..51] topology (4)
  //   [52]     primitive_restart (1)
  //   [53..54] polygon_mode (2)
  //   [55..56] cull_mode (2)
  //   [57]     front_face_cw (1)
  //   [58]     depth_clamp (1)
  //   [59]     rasterizer_discard (1)
  //   [60]     depth_test (1)
  //   [61]     depth_write (1)
  //   [62]     stencil_test (1)
  //   [63]     blend_enable (1)
  //
  // w1 layout (61 bits):
  //   [0..2]   depth_compare (3)
  //   [3..14]  stencil_front[0..3] (3 each)
  //   [15..26] stencil_back[0..3] (3 each)
  //   [27..31] blend_src_c (5)
  //   [32..36] blend_dst_c (5)
  //   [37..39] blend_op_c (3)
  //   [40..44] blend_src_a (5)
  //   [45..49] blend_dst_a (5)
  //   [50..52] blend_op_a (3)
  //   [53..56] color_write_mask (4)
  //   [57..60] samples (4)
  //
  // w2 layout (20 bits):
  //   [0..9]   color_format (10)
  //   [10..19] depth_format (10)

  static PipelineKey Pack(uint16_t vs_id, uint16_t ps_id, uint16_t layout_id, uint32_t topology,
                          bool primitive_restart, uint32_t polygon_mode, uint32_t cull_mode,
                          bool front_face_cw, bool depth_clamp, bool rasterizer_discard,
                          bool depth_test, bool depth_write, bool stencil_test, bool blend_enable,
                          uint32_t depth_compare, const uint32_t stencil_front[4],
                          const uint32_t stencil_back[4], const uint32_t blend[6],
                          uint32_t color_write_mask, uint32_t samples, uint32_t color_format,
                          uint32_t depth_format) noexcept {
    PipelineKey k;
    k.w0 = uint64_t(vs_id) | (uint64_t(ps_id) << 16) | (uint64_t(layout_id) << 32) |
           (uint64_t(topology & 0xFu) << 48) | (uint64_t(primitive_restart ? 1u : 0u) << 52) |
           (uint64_t(polygon_mode & 3u) << 53) | (uint64_t(cull_mode & 3u) << 55) |
           (uint64_t(front_face_cw ? 1u : 0u) << 57) | (uint64_t(depth_clamp ? 1u : 0u) << 58) |
           (uint64_t(rasterizer_discard ? 1u : 0u) << 59) | (uint64_t(depth_test ? 1u : 0u) << 60) |
           (uint64_t(depth_write ? 1u : 0u) << 61) | (uint64_t(stencil_test ? 1u : 0u) << 62) |
           (uint64_t(blend_enable ? 1u : 0u) << 63);
    k.w1 = uint64_t(depth_compare & 7u) | (uint64_t(stencil_front[0] & 7u) << 3) |
           (uint64_t(stencil_front[1] & 7u) << 6) | (uint64_t(stencil_front[2] & 7u) << 9) |
           (uint64_t(stencil_front[3] & 7u) << 12) | (uint64_t(stencil_back[0] & 7u) << 15) |
           (uint64_t(stencil_back[1] & 7u) << 18) | (uint64_t(stencil_back[2] & 7u) << 21) |
           (uint64_t(stencil_back[3] & 7u) << 24) | (uint64_t(blend[0] & 0x1Fu) << 27) |
           (uint64_t(blend[1] & 0x1Fu) << 32) | (uint64_t(blend[2] & 7u) << 37) |
           (uint64_t(blend[3] & 0x1Fu) << 40) | (uint64_t(blend[4] & 0x1Fu) << 45) |
           (uint64_t(blend[5] & 7u) << 50) | (uint64_t(color_write_mask & 0xFu) << 53) |
           (uint64_t(samples & 0xFu) << 57);
    k.w2 = uint64_t(color_format & 0x3FFu) | (uint64_t(depth_format & 0x3FFu) << 10);
    return k;
  }

  bool operator==(const PipelineKey& o) const noexcept {
    return w0 == o.w0 && w1 == o.w1 && w2 == o.w2;
  }
  uint64_t Hash() const noexcept {
    uint64_t h = w0 ^ (w1 * 0x9E3779B97F4A7C15ull) ^ (w2 * 0xBF58476D1CE4E5B9ull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    return h;
  }
  struct Hasher {
    size_t operator()(const PipelineKey& k) const noexcept { return size_t(k.Hash()); }
  };
};

// Run-independent identity of a graphics pipeline, used by the persistent shader cache
// (shader_storage.h): the PipelineKey's per-run module / layout IDs are replaced by the
// SPIR-V content hashes and the texture / sampler binding counts of the layout.
struct StablePipelineKey {
  uint64_t vs_hash = 0;
  uint64_t ps_hash = 0;
  uint64_t layout_key = 0;  // PipelineCache::LayoutKey(textures/samplers VS, PS)
  uint64_t state0 = 0;      // PipelineKey::w0 >> 48 (topology .. blend_enable)
  uint64_t w1 = 0;
  uint64_t w2 = 0;

  bool operator==(const StablePipelineKey&) const noexcept = default;
  struct Hasher {
    size_t operator()(const StablePipelineKey& k) const noexcept {
      uint64_t h = k.vs_hash ^ (k.ps_hash * 0x9E3779B97F4A7C15ull) ^
                   (k.layout_key * 0xBF58476D1CE4E5B9ull) ^ (k.state0 * 0x94D049BB133111EBull) ^
                   (k.w1 * 0xD6E8FEB86659FD93ull) ^ (k.w2 * 0xFF51AFD7ED558CCDull);
      h ^= h >> 33;
      h *= 0xC4CEB9FE1A85EC53ull;
      h ^= h >> 33;
      return size_t(h);
    }
  };
};

// Guest-thread shader / pipeline creation counters (relaxed atomics, never reset; the
// --ssx_native_perf_stats report and the shutdown summary take deltas).
struct GuestCreationStats {
  std::atomic<uint64_t> translations{0};  // SPIR-V translations (incl. ucode analysis)
  std::atomic<uint64_t> translate_ns{0};
  std::atomic<uint64_t> modules{0};  // vkCreateShaderModule
  std::atomic<uint64_t> module_ns{0};
  std::atomic<uint64_t> pipelines{0};  // vkCreateGraphicsPipelines
  std::atomic<uint64_t> pipeline_ns{0};
  std::atomic<uint64_t> prewarm_pipeline_hits{0};  // pipelines adopted from the pre-warm
  std::atomic<uint64_t> prewarm_shader_hits{0};    // translations adopted from the pre-warm
};
GuestCreationStats& GuestCreation();

// Plain copy of GuestCreationStats for deltas.
struct GuestCreationSnapshot {
  uint64_t translations = 0, translate_ns = 0, modules = 0, module_ns = 0, pipelines = 0,
           pipeline_ns = 0, prewarm_pipeline_hits = 0, prewarm_shader_hits = 0;
  static GuestCreationSnapshot Take() noexcept {
    const GuestCreationStats& s = GuestCreation();
    GuestCreationSnapshot r;
    r.translations = s.translations.load(std::memory_order_relaxed);
    r.translate_ns = s.translate_ns.load(std::memory_order_relaxed);
    r.modules = s.modules.load(std::memory_order_relaxed);
    r.module_ns = s.module_ns.load(std::memory_order_relaxed);
    r.pipelines = s.pipelines.load(std::memory_order_relaxed);
    r.pipeline_ns = s.pipeline_ns.load(std::memory_order_relaxed);
    r.prewarm_pipeline_hits = s.prewarm_pipeline_hits.load(std::memory_order_relaxed);
    r.prewarm_shader_hits = s.prewarm_shader_hits.load(std::memory_order_relaxed);
    return r;
  }
  GuestCreationSnapshot operator-(const GuestCreationSnapshot& o) const noexcept {
    GuestCreationSnapshot r;
    r.translations = translations - o.translations;
    r.translate_ns = translate_ns - o.translate_ns;
    r.modules = modules - o.modules;
    r.module_ns = module_ns - o.module_ns;
    r.pipelines = pipelines - o.pipelines;
    r.pipeline_ns = pipeline_ns - o.pipeline_ns;
    r.prewarm_pipeline_hits = prewarm_pipeline_hits - o.prewarm_pipeline_hits;
    r.prewarm_shader_hits = prewarm_shader_hits - o.prewarm_shader_hits;
    return r;
  }
  uint64_t total_ns() const noexcept { return translate_ns + module_ns + pipeline_ns; }
};

// Packed 22-bit sampler key (UINT32_MAX reserved as empty cache sentinel).
using SamplerKey = uint32_t;

inline SamplerKey PackSamplerKey(uint32_t clamp_x, uint32_t clamp_y, uint32_t clamp_z,
                                 uint32_t border_color, bool mag_linear, bool min_linear,
                                 bool mip_linear, bool mip_base_map, uint32_t mip_min_level,
                                 uint32_t aniso) noexcept {
  return (clamp_x & 7u) | ((clamp_y & 7u) << 3) | ((clamp_z & 7u) << 6) |
         ((border_color & 3u) << 9) | (uint32_t(mag_linear) << 11) |
         (uint32_t(min_linear) << 12) | (uint32_t(mip_linear) << 13) |
         (uint32_t(mip_base_map) << 14) | ((mip_min_level & 0xFu) << 15) |
         ((aniso & 7u) << 19);
}

class PipelineCache {
 public:
  static constexpr uint32_t kFastPipelineCacheSize = 512u;
  static constexpr uint32_t kFastSamplerCacheSize = 256u;
  static constexpr uint32_t kFastLayoutCacheSize = 64u;

  PipelineCache() = default;
  ~PipelineCache();
  PipelineCache(const PipelineCache&) = delete;
  PipelineCache& operator=(const PipelineCache&) = delete;

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                  uint32_t shared_memory_binding_count);
  void Shutdown();

  VkDescriptorSetLayout shared_memory_layout() const { return shared_memory_layout_; }
  VkDescriptorSetLayout constants_layout() const { return constants_layout_; }
  uint32_t shared_memory_binding_count() const { return shared_memory_binding_count_; }

  const PipelineLayoutEntry* GetPipelineLayout(uint32_t textures_vertex, uint32_t samplers_vertex,
                                               uint32_t textures_pixel, uint32_t samplers_pixel);
  uint16_t GetShaderModuleId(std::span<const uint32_t> spirv);
  VkShaderModule GetShaderModule(std::span<const uint32_t> spirv);
  VkPipeline GetPipeline(const PipelineKey& key);
  VkSampler GetSampler(SamplerKey key);

  size_t pipeline_count() const { return pipelines_.size(); }
  size_t pipeline_failures() const { return pipeline_failures_; }

  // --- Persistent cache / pre-warm (shader_storage.cpp) ------------------------------
  static uint64_t LayoutKey(uint32_t textures_vertex, uint32_t samplers_vertex,
                            uint32_t textures_pixel, uint32_t samplers_pixel) noexcept {
    return (uint64_t(textures_vertex) << 48) | (uint64_t(samplers_vertex) << 32) |
           (uint64_t(textures_pixel) << 16) | uint64_t(samplers_pixel);
  }
  static uint64_t SpirvHash(std::span<const uint32_t> spirv) noexcept;
  // vkCreateShaderModule for translated guest shaders. Applies the --ssx_native_spirv_relax
  // diagnostic rewrite (if enabled) to the module contents only; keys and SpirvHash stay those
  // of the unmodified translation.
  static VkShaderModule CreateGuestShaderModule(const rex::ui::vulkan::VulkanDevice* device,
                                                std::span<const uint32_t> spirv);
  // Replaces the (empty) VkPipelineCache with one seeded from already validated disk data.
  // Call only before the guest draws (gpu_mutex_ held, no pre-warm workers running).
  bool SeedVkPipelineCache(std::span<const uint8_t> data);
  // Serialized VkPipelineCache contents (vkGetPipelineCacheData; thread-safe).
  std::vector<uint8_t> GetVkPipelineCacheData() const;
  // Thread-safe: creates a pipeline from explicit modules / layout and the state bits of
  // `state` (its module / layout IDs are ignored). Returns VK_NULL_HANDLE on failure.
  VkPipeline CreatePipeline(VkShaderModule vs, VkShaderModule ps, VkPipelineLayout layout,
                            const PipelineKey& state) const;
  // Thread-safe: pipeline layout owned by the pre-warm (identically defined, hence
  // compatible, with the draw path's layout for the same LayoutKey).
  VkPipelineLayout GetPrewarmLayout(uint64_t layout_key);
  // Thread-safe: hands a pre-warmed pipeline to the draw path (GetPipeline adopts it on its
  // first miss for that stable key). Destroys `pipeline` if the key is already present.
  void AddPrewarmedPipeline(const StablePipelineKey& key, VkPipeline pipeline);
  size_t prewarmed_pipeline_count() const;

 private:
  struct FastPipelineSlot {
    PipelineKey key{};
    VkPipeline pipeline = VK_NULL_HANDLE;
  };
  struct FastSamplerSlot {
    SamplerKey key = UINT32_MAX;
    VkSampler sampler = VK_NULL_HANDLE;
  };
  struct FastLayoutSlot {
    uint64_t key = UINT64_MAX;
    const PipelineLayoutEntry* entry = nullptr;
  };

  VkDescriptorSetLayout GetTextureSetLayout(bool is_vertex, uint32_t textures, uint32_t samplers);
  VkDescriptorSetLayout CreateTextureSetLayout(bool is_vertex, uint32_t textures,
                                               uint32_t samplers) const;
  StablePipelineKey MakeStableKey(const PipelineKey& key) const;

  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  uint32_t shared_memory_binding_count_ = 1;
  VkDescriptorSetLayout empty_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout shared_memory_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout constants_layout_ = VK_NULL_HANDLE;
  VkPipelineCache vk_pipeline_cache_ = VK_NULL_HANDLE;

  std::unordered_map<uint64_t, VkDescriptorSetLayout> texture_set_layouts_;
  std::unordered_map<uint64_t, PipelineLayoutEntry> pipeline_layouts_;
  std::unordered_map<const uint32_t*, uint16_t> shader_module_ids_;
  std::vector<VkShaderModule> modules_by_id_;
  std::vector<uint64_t> module_hashes_by_id_;
  std::unordered_map<uint64_t, uint16_t> module_ids_by_hash_;
  std::vector<VkPipelineLayout> layouts_by_id_;
  std::vector<uint64_t> layout_keys_by_id_;
  uint16_t next_layout_id_ = 1;

  PipelineKey last_pipeline_key_{};
  VkPipeline last_pipeline_ = VK_NULL_HANDLE;
  std::array<FastPipelineSlot, kFastPipelineCacheSize> fast_pipelines_{};
  std::array<FastSamplerSlot, kFastSamplerCacheSize> fast_samplers_{};
  std::array<FastLayoutSlot, kFastLayoutCacheSize> fast_layouts_{};

  std::unordered_map<PipelineKey, VkPipeline, PipelineKey::Hasher> pipelines_;
  std::unordered_map<SamplerKey, VkSampler> samplers_;
  size_t pipeline_failures_ = 0;

  // Pre-warm state, shared with the shader_storage worker threads.
  mutable std::mutex prewarm_mutex_;
  std::unordered_map<StablePipelineKey, VkPipeline, StablePipelineKey::Hasher> prewarmed_;
  std::unordered_map<uint64_t, VkDescriptorSetLayout> prewarm_set_layouts_;
  std::unordered_map<uint64_t, VkPipelineLayout> prewarm_layouts_;
};

}  // namespace ssx::native
