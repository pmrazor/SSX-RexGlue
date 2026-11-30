// ssx - Native Vulkan pipeline cache (Milestone M1 part C).
//
// Descriptor set / pipeline layouts matching SpirvShaderTranslator's fixed
// binding model (set 0 = xe_shared_memory SSBO array, set 1 = 5 constant UBOs,
// set 2 / 3 = VS / PS sampled images followed by samplers), graphics pipelines
// for dynamic rendering keyed by a POD state key, shader modules and samplers.

#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <vector>

#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/device.h>

namespace ssx::native {

struct PipelineLayoutEntry {
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkDescriptorSetLayout textures_vertex = VK_NULL_HANDLE;
  VkDescriptorSetLayout textures_pixel = VK_NULL_HANDLE;
};

// All fields are plain uint32/uint64 so the key can be hashed / compared bytewise.
struct PipelineKey {
  uint64_t vertex_module = 0;
  uint64_t fragment_module = 0;
  uint64_t layout = 0;
  uint32_t topology = 0;  // VkPrimitiveTopology
  uint32_t primitive_restart = 0;
  uint32_t polygon_mode = 0;  // VkPolygonMode
  uint32_t cull_mode = 0;     // VkCullModeFlags
  uint32_t front_face_cw = 0;
  uint32_t depth_clamp = 0;
  uint32_t rasterizer_discard = 0;
  uint32_t depth_test = 0;
  uint32_t depth_write = 0;
  uint32_t depth_compare = 0;  // VkCompareOp
  uint32_t stencil_test = 0;
  uint32_t stencil_front[4] = {};  // fail, pass, depth_fail, compare
  uint32_t stencil_back[4] = {};
  uint32_t blend_enable = 0;
  uint32_t blend[6] = {};  // src_c, dst_c, op_c, src_a, dst_a, op_a (Vk enums)
  uint32_t color_write_mask = 0;
  uint32_t color_format = 0;  // VkFormat, 0 = no color attachment
  uint32_t depth_format = 0;  // VkFormat, 0 = no depth attachment
  uint32_t samples = 1;

  bool operator==(const PipelineKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
  struct Hasher {
    size_t operator()(const PipelineKey& k) const {
      return size_t(rex::XXHasher<PipelineKey>{}(k));
    }
  };
};

struct SamplerKey {
  uint32_t clamp_x = 0, clamp_y = 0, clamp_z = 0;
  uint32_t border_color = 0;
  uint32_t mag_linear = 0, min_linear = 0, mip_linear = 0;
  uint32_t mip_base_map = 0;
  uint32_t mip_min_level = 0;
  uint32_t aniso = 0;  // xenos::AnisoFilter

  bool operator==(const SamplerKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
  struct Hasher {
    size_t operator()(const SamplerKey& k) const {
      return size_t(rex::XXHasher<SamplerKey>{}(k));
    }
  };
};

class PipelineCache {
 public:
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
  VkShaderModule GetShaderModule(std::span<const uint32_t> spirv);
  VkPipeline GetPipeline(const PipelineKey& key);
  VkSampler GetSampler(const SamplerKey& key);

  size_t pipeline_count() const { return pipelines_.size(); }
  size_t pipeline_failures() const { return pipeline_failures_; }

 private:
  VkDescriptorSetLayout GetTextureSetLayout(bool is_vertex, uint32_t textures, uint32_t samplers);

  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  uint32_t shared_memory_binding_count_ = 1;
  VkDescriptorSetLayout empty_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout shared_memory_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout constants_layout_ = VK_NULL_HANDLE;
  VkPipelineCache vk_pipeline_cache_ = VK_NULL_HANDLE;

  std::unordered_map<uint64_t, VkDescriptorSetLayout> texture_set_layouts_;
  std::unordered_map<uint64_t, PipelineLayoutEntry> pipeline_layouts_;
  std::unordered_map<const uint32_t*, VkShaderModule> shader_modules_;
  std::unordered_map<PipelineKey, VkPipeline, PipelineKey::Hasher> pipelines_;
  std::unordered_map<SamplerKey, VkSampler, SamplerKey::Hasher> samplers_;
  size_t pipeline_failures_ = 0;
};

}  // namespace ssx::native
