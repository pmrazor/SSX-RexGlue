// ssx - Native Vulkan pipeline cache (M4: compact 24B PipelineKey, uint32 SamplerKey, fast caches).

#include "native_renderer/pipeline_cache.h"

#include <array>

#include <xxh3.h>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

#include "native_renderer/perf_stats.h"
#include "native_renderer/shader_storage.h"
#include "native_renderer/vk_extra_functions.h"

REXCVAR_DEFINE_INT32(
    ssx_native_spirv_relax, -1, "SSX",
    "Bit mask of SPIR-V rewrites applied to translated guest shaders before "
    "vkCreateShaderModule. 1 = drop NoContraction decorations (SPIRV-Cross turns every such "
    "add/mul into a call to a [[clang::optnone]] spvFAdd/spvFMul helper, which made races "
    "GPU-bound on Apple Silicon: 27 -> 88 fps on an M1 Pro), 2 = drop the "
    "SignedZeroInfNanPreserve execution mode (MoltenVK then compiles with fast math; broke "
    "some textures on macOS), 4 = drop DenormFlushToZero / RoundingModeRTE execution modes, "
    "8 = drop Invariant decorations. 0 = off. -1 (default) = 1 on MoltenVK, 0 elsewhere. "
    "May change rounding / NaN behaviour.")
    .range(-1, 15)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace ssx::native {

namespace {

// --ssx_native_spirv_relax: removes the selected decorations / execution modes. Removing whole
// instructions keeps the module valid (the capabilities stay declared, which is allowed).
std::vector<uint32_t> RelaxSpirv(std::span<const uint32_t> in, uint32_t mask) {
  constexpr uint32_t kOpExecutionMode = 16, kOpDecorate = 71;
  constexpr uint32_t kDecorationInvariant = 18, kDecorationNoContraction = 42;
  constexpr uint32_t kModeDenormFlushToZero = 4460, kModeSignedZeroInfNanPreserve = 4461,
                     kModeRoundingModeRTE = 4462;
  std::vector<uint32_t> out;
  out.reserve(in.size());
  if (in.size() < 5) {
    out.assign(in.begin(), in.end());
    return out;
  }
  out.insert(out.end(), in.begin(), in.begin() + 5);
  for (size_t i = 5; i < in.size();) {
    const uint32_t count = in[i] >> 16;
    const uint32_t op = in[i] & 0xFFFFu;
    if (count == 0 || i + count > in.size()) {
      out.insert(out.end(), in.begin() + i, in.end());
      break;
    }
    bool drop = false;
    if (op == kOpDecorate && count >= 3) {
      drop = ((mask & 1u) && in[i + 2] == kDecorationNoContraction) ||
             ((mask & 8u) && in[i + 2] == kDecorationInvariant);
    } else if (op == kOpExecutionMode && count >= 3) {
      drop = ((mask & 2u) && in[i + 2] == kModeSignedZeroInfNanPreserve) ||
             ((mask & 4u) && (in[i + 2] == kModeDenormFlushToZero ||
                              in[i + 2] == kModeRoundingModeRTE));
    }
    if (!drop) {
      out.insert(out.end(), in.begin() + i, in.begin() + i + count);
    }
    i += count;
  }
  return out;
}

}  // namespace

VkShaderModule PipelineCache::CreateGuestShaderModule(const rex::ui::vulkan::VulkanDevice* device,
                                                      std::span<const uint32_t> spirv) {
  static const uint32_t relax_mask = [device] {
    const int32_t requested = REXCVAR_GET(ssx_native_spirv_relax);
    const bool moltenvk = device && device->properties().driverID == VK_DRIVER_ID_MOLTENVK;
    const uint32_t mask = requested >= 0 ? uint32_t(requested) : (moltenvk ? 1u : 0u);
    if (requested < 0 && mask) {
      REXLOG_INFO("PipelineCache: MoltenVK: dropping NoContraction from guest shaders "
                  "(--ssx_native_spirv_relax=1 by default; set 0 to keep it)");
    } else if (mask) {
      REXLOG_WARN("PipelineCache: --ssx_native_spirv_relax={}: guest shader SPIR-V rewritten "
                  "(1 NoContraction, 2 SignedZeroInfNanPreserve, 4 denorm/RTE, 8 Invariant)",
                  mask);
    }
    return mask;
  }();
  if (relax_mask) {
    const std::vector<uint32_t> relaxed = RelaxSpirv(spirv, relax_mask);
    return rex::ui::vulkan::util::CreateShaderModule(device, relaxed.data(),
                                                     relaxed.size() * sizeof(uint32_t));
  }
  return rex::ui::vulkan::util::CreateShaderModule(device, spirv.data(), spirv.size_bytes());
}

namespace xenos = rex::graphics::xenos;
using rex::graphics::SpirvShaderTranslator;

GuestCreationStats& GuestCreation() {
  static GuestCreationStats stats;
  return stats;
}

uint64_t PipelineCache::SpirvHash(std::span<const uint32_t> spirv) noexcept {
  return spirv.empty() ? 0u : XXH3_64bits(spirv.data(), spirv.size_bytes());
}

PipelineCache::~PipelineCache() { Shutdown(); }

bool PipelineCache::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                               uint32_t shared_memory_binding_count) {
  vulkan_device_ = vulkan_device;
  shared_memory_binding_count_ = shared_memory_binding_count;
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  modules_by_id_.assign(1u, VK_NULL_HANDLE);
  module_hashes_by_id_.assign(1u, 0u);
  layouts_by_id_.assign(1u, VK_NULL_HANDLE);
  layout_keys_by_id_.assign(1u, 0u);
  next_layout_id_ = 1u;
  last_pipeline_ = VK_NULL_HANDLE;
  fast_pipelines_.fill({});
  for (auto& s : fast_samplers_) {
    s = FastSamplerSlot{};
  }
  for (auto& l : fast_layouts_) {
    l = FastLayoutSlot{};
  }

  VkDescriptorSetLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  if (dfn.vkCreateDescriptorSetLayout(device, &info, nullptr, &empty_layout_) != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: failed to create the empty descriptor set layout");
    return false;
  }

  const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

  VkDescriptorSetLayoutBinding shared_binding{};
  shared_binding.binding = 0;
  shared_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  shared_binding.descriptorCount = shared_memory_binding_count_;
  shared_binding.stageFlags = stages;
  info.bindingCount = 1;
  info.pBindings = &shared_binding;
  if (dfn.vkCreateDescriptorSetLayout(device, &info, nullptr, &shared_memory_layout_) !=
      VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: failed to create the shared memory descriptor set layout");
    return false;
  }

  std::array<VkDescriptorSetLayoutBinding, SpirvShaderTranslator::kConstantBufferCount>
      constant_bindings{};
  for (uint32_t i = 0; i < SpirvShaderTranslator::kConstantBufferCount; ++i) {
    constant_bindings[i].binding = i;
    constant_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    constant_bindings[i].descriptorCount = 1;
    constant_bindings[i].stageFlags = stages;
  }
  constant_bindings[SpirvShaderTranslator::kConstantBufferFloatVertex].stageFlags =
      VK_SHADER_STAGE_VERTEX_BIT;
  constant_bindings[SpirvShaderTranslator::kConstantBufferFloatPixel].stageFlags =
      VK_SHADER_STAGE_FRAGMENT_BIT;
  info.bindingCount = uint32_t(constant_bindings.size());
  info.pBindings = constant_bindings.data();
  if (dfn.vkCreateDescriptorSetLayout(device, &info, nullptr, &constants_layout_) != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: failed to create the constants descriptor set layout");
    return false;
  }

  VkPipelineCacheCreateInfo cache_info{};
  cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  if (ExtraVk().vkCreatePipelineCache(device, &cache_info, nullptr, &vk_pipeline_cache_) !=
      VK_SUCCESS) {
    REXLOG_WARN("PipelineCache: vkCreatePipelineCache failed; pipelines are created uncached");
    vk_pipeline_cache_ = VK_NULL_HANDLE;
  }

  return true;
}

bool PipelineCache::SeedVkPipelineCache(std::span<const uint8_t> data) {
  if (!vulkan_device_ || data.empty()) {
    return false;
  }
  VkPipelineCacheCreateInfo cache_info{};
  cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  cache_info.initialDataSize = data.size();
  cache_info.pInitialData = data.data();
  VkPipelineCache seeded = VK_NULL_HANDLE;
  if (ExtraVk().vkCreatePipelineCache(vulkan_device_->device(), &cache_info, nullptr, &seeded) !=
      VK_SUCCESS) {
    REXLOG_WARN("PipelineCache: vkCreatePipelineCache rejected the cached data ({} bytes)",
                data.size());
    return false;
  }
  if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
    ExtraVk().vkDestroyPipelineCache(vulkan_device_->device(), vk_pipeline_cache_, nullptr);
  }
  vk_pipeline_cache_ = seeded;
  return true;
}

std::vector<uint8_t> PipelineCache::GetVkPipelineCacheData() const {
  std::vector<uint8_t> data;
  if (!vulkan_device_ || vk_pipeline_cache_ == VK_NULL_HANDLE) {
    return data;
  }
  const VkDevice device = vulkan_device_->device();
  size_t size = 0;
  if (ExtraVk().vkGetPipelineCacheData(device, vk_pipeline_cache_, &size, nullptr) !=
          VK_SUCCESS ||
      !size) {
    return data;
  }
  data.resize(size);
  // VK_INCOMPLETE if pipelines were added between the two calls; the prefix is still valid.
  const VkResult res =
      ExtraVk().vkGetPipelineCacheData(device, vk_pipeline_cache_, &size, data.data());
  if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
    data.clear();
    return data;
  }
  data.resize(size);
  return data;
}

void PipelineCache::Shutdown() {
  if (!vulkan_device_) {
    return;
  }
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  for (auto& [k, p] : pipelines_) {
    if (p != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, p, nullptr);
    }
  }
  pipelines_.clear();
  {
    std::lock_guard lock(prewarm_mutex_);
    for (auto& [k, p] : prewarmed_) {
      dfn.vkDestroyPipeline(device, p, nullptr);
    }
    prewarmed_.clear();
    for (auto& [k, l] : prewarm_layouts_) {
      dfn.vkDestroyPipelineLayout(device, l, nullptr);
    }
    prewarm_layouts_.clear();
    for (auto& [k, l] : prewarm_set_layouts_) {
      dfn.vkDestroyDescriptorSetLayout(device, l, nullptr);
    }
    prewarm_set_layouts_.clear();
  }
  if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
    ExtraVk().vkDestroyPipelineCache(device, vk_pipeline_cache_, nullptr);
    vk_pipeline_cache_ = VK_NULL_HANDLE;
  }
  for (auto& [k, s] : samplers_) {
    dfn.vkDestroySampler(device, s, nullptr);
  }
  samplers_.clear();
  for (size_t i = 1; i < modules_by_id_.size(); ++i) {
    if (modules_by_id_[i] != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, modules_by_id_[i], nullptr);
    }
  }
  modules_by_id_.clear();
  module_hashes_by_id_.clear();
  shader_module_ids_.clear();
  module_ids_by_hash_.clear();
  for (auto& [k, l] : pipeline_layouts_) {
    dfn.vkDestroyPipelineLayout(device, l.layout, nullptr);
  }
  pipeline_layouts_.clear();
  layouts_by_id_.clear();
  layout_keys_by_id_.clear();
  next_layout_id_ = 1u;
  for (auto& [k, l] : texture_set_layouts_) {
    dfn.vkDestroyDescriptorSetLayout(device, l, nullptr);
  }
  texture_set_layouts_.clear();
  last_pipeline_ = VK_NULL_HANDLE;
  fast_pipelines_.fill({});
  for (auto& s : fast_samplers_) {
    s = FastSamplerSlot{};
  }
  for (auto& l : fast_layouts_) {
    l = FastLayoutSlot{};
  }
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                              constants_layout_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                              shared_memory_layout_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                              empty_layout_);
  vulkan_device_ = nullptr;
}

VkDescriptorSetLayout PipelineCache::GetTextureSetLayout(bool is_vertex, uint32_t textures,
                                                         uint32_t samplers) {
  if (!textures && !samplers) {
    return empty_layout_;
  }
  const uint64_t key = (uint64_t(is_vertex) << 63) | (uint64_t(textures) << 32) | samplers;
  if (auto it = texture_set_layouts_.find(key); it != texture_set_layouts_.end()) {
    return it->second;
  }
  const VkDescriptorSetLayout layout = CreateTextureSetLayout(is_vertex, textures, samplers);
  if (layout != VK_NULL_HANDLE) {
    texture_set_layouts_.emplace(key, layout);
  }
  return layout;
}

VkDescriptorSetLayout PipelineCache::CreateTextureSetLayout(bool is_vertex, uint32_t textures,
                                                            uint32_t samplers) const {
  std::vector<VkDescriptorSetLayoutBinding> bindings(textures + samplers);
  const VkShaderStageFlags stage =
      is_vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
  for (uint32_t i = 0; i < textures + samplers; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType =
        i < textures ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = stage;
  }
  VkDescriptorSetLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  info.bindingCount = uint32_t(bindings.size());
  info.pBindings = bindings.data();
  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  if (vulkan_device_->functions().vkCreateDescriptorSetLayout(vulkan_device_->device(), &info,
                                                              nullptr, &layout) != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: failed to create texture set layout ({} textures, {} samplers)",
                 textures, samplers);
    return VK_NULL_HANDLE;
  }
  return layout;
}

const PipelineLayoutEntry* PipelineCache::GetPipelineLayout(uint32_t textures_vertex,
                                                            uint32_t samplers_vertex,
                                                            uint32_t textures_pixel,
                                                            uint32_t samplers_pixel) {
  const uint64_t key = LayoutKey(textures_vertex, samplers_vertex, textures_pixel, samplers_pixel);
  const uint32_t fast_idx =
      uint32_t(((key ^ (key >> 32)) * 0x9E3779B97F4A7C15ull) >> 58) & (kFastLayoutCacheSize - 1u);
  FastLayoutSlot& fast = fast_layouts_[fast_idx];
  if (fast.entry && fast.key == key) {
    return fast.entry;
  }
  if (auto it = pipeline_layouts_.find(key); it != pipeline_layouts_.end()) {
    fast.key = key;
    fast.entry = &it->second;
    return fast.entry;
  }
  PipelineLayoutEntry entry;
  entry.textures_vertex = GetTextureSetLayout(true, textures_vertex, samplers_vertex);
  entry.textures_pixel = GetTextureSetLayout(false, textures_pixel, samplers_pixel);
  if (entry.textures_vertex == VK_NULL_HANDLE || entry.textures_pixel == VK_NULL_HANDLE) {
    return nullptr;
  }
  std::array<VkDescriptorSetLayout, SpirvShaderTranslator::kDescriptorSetCount> set_layouts{};
  set_layouts[SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram] = shared_memory_layout_;
  set_layouts[SpirvShaderTranslator::kDescriptorSetConstants] = constants_layout_;
  set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesVertex] = entry.textures_vertex;
  set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesPixel] = entry.textures_pixel;
  VkPipelineLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  info.setLayoutCount = uint32_t(set_layouts.size());
  info.pSetLayouts = set_layouts.data();
  if (vulkan_device_->functions().vkCreatePipelineLayout(vulkan_device_->device(), &info, nullptr,
                                                         &entry.layout) != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: vkCreatePipelineLayout failed");
    return nullptr;
  }
  assert_true(next_layout_id_ < UINT16_MAX);
  entry.id = next_layout_id_++;
  if (layouts_by_id_.size() <= entry.id) {
    layouts_by_id_.resize(size_t(entry.id) + 1u, VK_NULL_HANDLE);
    layout_keys_by_id_.resize(size_t(entry.id) + 1u, 0u);
  }
  layouts_by_id_[entry.id] = entry.layout;
  layout_keys_by_id_[entry.id] = key;
  auto [it, _] = pipeline_layouts_.emplace(key, entry);
  fast.key = key;
  fast.entry = &it->second;
  return fast.entry;
}

uint16_t PipelineCache::GetShaderModuleId(std::span<const uint32_t> spirv) {
  if (spirv.empty()) {
    return 0u;
  }
  if (auto it = shader_module_ids_.find(spirv.data()); it != shader_module_ids_.end()) {
    return it->second;
  }
  // Identical SPIR-V from different translations (e.g. VS variants whose patched dwords the
  // translation ignores) shares one module, so equal pipelines get equal PipelineKeys (and one
  // pre-warmed pipeline is not adopted by one key and re-created for the other).
  const uint64_t spirv_hash = SpirvHash(spirv);
  if (auto it = module_ids_by_hash_.find(spirv_hash); it != module_ids_by_hash_.end()) {
    shader_module_ids_.emplace(spirv.data(), it->second);
    return it->second;
  }
  const uint64_t t0 = PerfNowNs();
  VkShaderModule module = CreateGuestShaderModule(vulkan_device_, spirv);
  if (module == VK_NULL_HANDLE) {
    REXLOG_ERROR("PipelineCache: vkCreateShaderModule failed ({} words)", spirv.size());
    return 0u;
  }
  assert_true(modules_by_id_.size() < UINT16_MAX);
  const uint16_t id = uint16_t(modules_by_id_.size());
  modules_by_id_.push_back(module);
  module_hashes_by_id_.push_back(spirv_hash);
  shader_module_ids_.emplace(spirv.data(), id);
  module_ids_by_hash_.emplace(spirv_hash, id);
  GuestCreationStats& gs = GuestCreation();
  gs.modules.fetch_add(1, std::memory_order_relaxed);
  gs.module_ns.fetch_add(PerfNowNs() - t0, std::memory_order_relaxed);
  return id;
}

StablePipelineKey PipelineCache::MakeStableKey(const PipelineKey& key) const {
  const uint16_t vs_id = uint16_t(key.w0 & 0xFFFFu);
  const uint16_t ps_id = uint16_t((key.w0 >> 16) & 0xFFFFu);
  const uint16_t layout_id = uint16_t((key.w0 >> 32) & 0xFFFFu);
  StablePipelineKey s;
  s.vs_hash = vs_id < module_hashes_by_id_.size() ? module_hashes_by_id_[vs_id] : 0u;
  s.ps_hash = ps_id < module_hashes_by_id_.size() ? module_hashes_by_id_[ps_id] : 0u;
  s.layout_key = layout_id < layout_keys_by_id_.size() ? layout_keys_by_id_[layout_id] : 0u;
  s.state0 = key.w0 >> 48;
  s.w1 = key.w1;
  s.w2 = key.w2;
  return s;
}

VkPipelineLayout PipelineCache::GetPrewarmLayout(uint64_t layout_key) {
  if (!vulkan_device_) {
    return VK_NULL_HANDLE;
  }
  std::lock_guard lock(prewarm_mutex_);
  if (auto it = prewarm_layouts_.find(layout_key); it != prewarm_layouts_.end()) {
    return it->second;
  }
  const uint32_t counts[4] = {uint32_t(layout_key >> 48) & 0xFFFFu,
                              uint32_t(layout_key >> 32) & 0xFFFFu,
                              uint32_t(layout_key >> 16) & 0xFFFFu, uint32_t(layout_key) & 0xFFFFu};
  // Sanity bound for keys read from disk (the translator binds at most 32 fetch constants).
  for (uint32_t c : counts) {
    if (c > 64u) {
      return VK_NULL_HANDLE;
    }
  }
  auto get_set_layout = [&](bool is_vertex, uint32_t textures,
                            uint32_t samplers) -> VkDescriptorSetLayout {
    if (!textures && !samplers) {
      return empty_layout_;
    }
    const uint64_t key = (uint64_t(is_vertex) << 63) | (uint64_t(textures) << 32) | samplers;
    if (auto it = prewarm_set_layouts_.find(key); it != prewarm_set_layouts_.end()) {
      return it->second;
    }
    const VkDescriptorSetLayout l = CreateTextureSetLayout(is_vertex, textures, samplers);
    if (l != VK_NULL_HANDLE) {
      prewarm_set_layouts_.emplace(key, l);
    }
    return l;
  };
  std::array<VkDescriptorSetLayout, SpirvShaderTranslator::kDescriptorSetCount> set_layouts{};
  set_layouts[SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram] = shared_memory_layout_;
  set_layouts[SpirvShaderTranslator::kDescriptorSetConstants] = constants_layout_;
  set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesVertex] =
      get_set_layout(true, counts[0], counts[1]);
  set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesPixel] =
      get_set_layout(false, counts[2], counts[3]);
  if (set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesVertex] == VK_NULL_HANDLE ||
      set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesPixel] == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  VkPipelineLayoutCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  info.setLayoutCount = uint32_t(set_layouts.size());
  info.pSetLayouts = set_layouts.data();
  VkPipelineLayout layout = VK_NULL_HANDLE;
  if (vulkan_device_->functions().vkCreatePipelineLayout(vulkan_device_->device(), &info, nullptr,
                                                         &layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  prewarm_layouts_.emplace(layout_key, layout);
  return layout;
}

void PipelineCache::AddPrewarmedPipeline(const StablePipelineKey& key, VkPipeline pipeline) {
  if (pipeline == VK_NULL_HANDLE) {
    return;
  }
  {
    std::lock_guard lock(prewarm_mutex_);
    if (prewarmed_.emplace(key, pipeline).second) {
      return;
    }
  }
  vulkan_device_->functions().vkDestroyPipeline(vulkan_device_->device(), pipeline, nullptr);
}

size_t PipelineCache::prewarmed_pipeline_count() const {
  std::lock_guard lock(prewarm_mutex_);
  return prewarmed_.size();
}

VkShaderModule PipelineCache::GetShaderModule(std::span<const uint32_t> spirv) {
  const uint16_t id = GetShaderModuleId(spirv);
  return id < modules_by_id_.size() ? modules_by_id_[id] : VK_NULL_HANDLE;
}

VkPipeline PipelineCache::GetPipeline(const PipelineKey& key) {
  if (last_pipeline_ != VK_NULL_HANDLE && key == last_pipeline_key_) {
    return last_pipeline_;
  }
  const uint32_t fast_idx = uint32_t(key.Hash()) & (kFastPipelineCacheSize - 1u);
  FastPipelineSlot& fast = fast_pipelines_[fast_idx];
  if (fast.pipeline != VK_NULL_HANDLE && fast.key == key) {
    last_pipeline_key_ = key;
    last_pipeline_ = fast.pipeline;
    return fast.pipeline;
  }
  if (auto it = pipelines_.find(key); it != pipelines_.end()) {
    if (it->second != VK_NULL_HANDLE) {
      fast.key = key;
      fast.pipeline = it->second;
      last_pipeline_key_ = key;
      last_pipeline_ = it->second;
    }
    return it->second;
  }

  const uint16_t vs_id = uint16_t(key.w0 & 0xFFFFu);
  const uint16_t ps_id = uint16_t((key.w0 >> 16) & 0xFFFFu);
  const uint16_t layout_id = uint16_t((key.w0 >> 32) & 0xFFFFu);
  const StablePipelineKey stable = MakeStableKey(key);

  VkPipeline pipeline = VK_NULL_HANDLE;
  {
    std::lock_guard lock(prewarm_mutex_);
    if (auto it = prewarmed_.find(stable); it != prewarmed_.end()) {
      pipeline = it->second;
      prewarmed_.erase(it);
    }
  }
  if (pipeline != VK_NULL_HANDLE) {
    GuestCreation().prewarm_pipeline_hits.fetch_add(1, std::memory_order_relaxed);
  } else {
    const VkShaderModule vs_mod =
        vs_id < modules_by_id_.size() ? modules_by_id_[vs_id] : VK_NULL_HANDLE;
    const VkShaderModule ps_mod =
        ps_id < modules_by_id_.size() ? modules_by_id_[ps_id] : VK_NULL_HANDLE;
    const VkPipelineLayout pipe_layout =
        layout_id < layouts_by_id_.size() ? layouts_by_id_[layout_id] : VK_NULL_HANDLE;
    const uint64_t t0 = PerfNowNs();
    pipeline = CreatePipeline(vs_mod, ps_mod, pipe_layout, key);
    GuestCreationStats& gs = GuestCreation();
    gs.pipelines.fetch_add(1, std::memory_order_relaxed);
    gs.pipeline_ns.fetch_add(PerfNowNs() - t0, std::memory_order_relaxed);
    if (pipeline == VK_NULL_HANDLE) {
      ++pipeline_failures_;
    } else {
      ShaderStorage::Get().RecordPipeline(stable);
    }
  }
  pipelines_.emplace(key, pipeline);
  if (pipeline != VK_NULL_HANDLE) {
    fast.key = key;
    fast.pipeline = pipeline;
    last_pipeline_key_ = key;
    last_pipeline_ = pipeline;
  }
  return pipeline;
}

VkPipeline PipelineCache::CreatePipeline(VkShaderModule vs_mod, VkShaderModule ps_mod,
                                         VkPipelineLayout pipe_layout,
                                         const PipelineKey& key) const {
  if (vs_mod == VK_NULL_HANDLE || pipe_layout == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  const uint32_t topology = uint32_t((key.w0 >> 48) & 0xFu);
  const bool primitive_restart = ((key.w0 >> 52) & 1u) != 0u;
  const uint32_t polygon_mode = uint32_t((key.w0 >> 53) & 3u);
  const uint32_t cull_mode = uint32_t((key.w0 >> 55) & 3u);
  const bool front_face_cw = ((key.w0 >> 57) & 1u) != 0u;
  const bool depth_clamp = ((key.w0 >> 58) & 1u) != 0u;
  const bool rasterizer_discard = ((key.w0 >> 59) & 1u) != 0u;
  const bool depth_test = ((key.w0 >> 60) & 1u) != 0u;
  const bool depth_write = ((key.w0 >> 61) & 1u) != 0u;
  const bool stencil_test = ((key.w0 >> 62) & 1u) != 0u;
  const bool blend_enable = ((key.w0 >> 63) & 1u) != 0u;

  const uint32_t depth_compare = uint32_t(key.w1 & 7u);
  const uint32_t stencil_front[4] = {
      uint32_t((key.w1 >> 3) & 7u), uint32_t((key.w1 >> 6) & 7u),
      uint32_t((key.w1 >> 9) & 7u), uint32_t((key.w1 >> 12) & 7u),
  };
  const uint32_t stencil_back[4] = {
      uint32_t((key.w1 >> 15) & 7u), uint32_t((key.w1 >> 18) & 7u),
      uint32_t((key.w1 >> 21) & 7u), uint32_t((key.w1 >> 24) & 7u),
  };
  const uint32_t blend_params[6] = {
      uint32_t((key.w1 >> 27) & 0x1Fu), uint32_t((key.w1 >> 32) & 0x1Fu),
      uint32_t((key.w1 >> 37) & 7u),    uint32_t((key.w1 >> 40) & 0x1Fu),
      uint32_t((key.w1 >> 45) & 0x1Fu), uint32_t((key.w1 >> 50) & 7u),
  };
  const uint32_t color_write_mask = uint32_t((key.w1 >> 53) & 0xFu);
  const uint32_t samples = uint32_t((key.w1 >> 57) & 0xFu);

  const VkFormat color_format = VkFormat(key.w2 & 0x3FFu);
  const VkFormat depth_format = VkFormat((key.w2 >> 10) & 0x3FFu);

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
  uint32_t stage_count = 0;
  stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[stage_count].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[stage_count].module = vs_mod;
  stages[stage_count].pName = "main";
  ++stage_count;
  if (ps_mod != VK_NULL_HANDLE && !rasterizer_discard) {
    stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stage_count].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[stage_count].module = ps_mod;
    stages[stage_count].pName = "main";
    ++stage_count;
  }

  VkPipelineVertexInputStateCreateInfo vertex_input{};
  vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly{};
  input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly.topology = VkPrimitiveTopology(topology);
  input_assembly.primitiveRestartEnable = primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineViewportStateCreateInfo viewport_state{};
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.viewportCount = 1;
  viewport_state.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo raster{};
  raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  raster.depthClampEnable = depth_clamp ? VK_TRUE : VK_FALSE;
  raster.rasterizerDiscardEnable = rasterizer_discard ? VK_TRUE : VK_FALSE;
  raster.polygonMode = VkPolygonMode(polygon_mode);
  raster.cullMode = VkCullModeFlags(cull_mode);
  raster.frontFace = front_face_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  raster.depthBiasEnable = depth_format != VK_FORMAT_UNDEFINED ? VK_TRUE : VK_FALSE;
  raster.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo multisample{};
  multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  multisample.rasterizationSamples = VkSampleCountFlagBits(samples);

  VkPipelineDepthStencilStateCreateInfo depth_stencil{};
  depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil.depthTestEnable = depth_test ? VK_TRUE : VK_FALSE;
  depth_stencil.depthWriteEnable = depth_write ? VK_TRUE : VK_FALSE;
  depth_stencil.depthCompareOp = VkCompareOp(depth_compare);
  depth_stencil.stencilTestEnable = stencil_test ? VK_TRUE : VK_FALSE;
  depth_stencil.front.failOp = VkStencilOp(stencil_front[0]);
  depth_stencil.front.passOp = VkStencilOp(stencil_front[1]);
  depth_stencil.front.depthFailOp = VkStencilOp(stencil_front[2]);
  depth_stencil.front.compareOp = VkCompareOp(stencil_front[3]);
  depth_stencil.back.failOp = VkStencilOp(stencil_back[0]);
  depth_stencil.back.passOp = VkStencilOp(stencil_back[1]);
  depth_stencil.back.depthFailOp = VkStencilOp(stencil_back[2]);
  depth_stencil.back.compareOp = VkCompareOp(stencil_back[3]);
  depth_stencil.maxDepthBounds = 1.0f;

  VkPipelineColorBlendAttachmentState blend_attachment{};
  blend_attachment.blendEnable = blend_enable ? VK_TRUE : VK_FALSE;
  blend_attachment.srcColorBlendFactor = VkBlendFactor(blend_params[0]);
  blend_attachment.dstColorBlendFactor = VkBlendFactor(blend_params[1]);
  blend_attachment.colorBlendOp = VkBlendOp(blend_params[2]);
  blend_attachment.srcAlphaBlendFactor = VkBlendFactor(blend_params[3]);
  blend_attachment.dstAlphaBlendFactor = VkBlendFactor(blend_params[4]);
  blend_attachment.alphaBlendOp = VkBlendOp(blend_params[5]);
  blend_attachment.colorWriteMask = color_write_mask;

  VkPipelineColorBlendStateCreateInfo blend{};
  blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  blend.attachmentCount = color_format != VK_FORMAT_UNDEFINED ? 1u : 0u;
  blend.pAttachments = &blend_attachment;

  static const VkDynamicState kDynamicStates[] = {
      VK_DYNAMIC_STATE_VIEWPORT,           VK_DYNAMIC_STATE_SCISSOR,
      VK_DYNAMIC_STATE_DEPTH_BIAS,         VK_DYNAMIC_STATE_BLEND_CONSTANTS,
      VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
      VK_DYNAMIC_STATE_STENCIL_REFERENCE,
  };
  VkPipelineDynamicStateCreateInfo dynamic{};
  dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic.dynamicStateCount = uint32_t(std::size(kDynamicStates));
  dynamic.pDynamicStates = kDynamicStates;

  VkPipelineRenderingCreateInfo rendering{};
  rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  rendering.colorAttachmentCount = color_format != VK_FORMAT_UNDEFINED ? 1u : 0u;
  rendering.pColorAttachmentFormats = &color_format;
  rendering.depthAttachmentFormat = depth_format;
  rendering.stencilAttachmentFormat = depth_format;

  VkGraphicsPipelineCreateInfo pipeline_info{};
  pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_info.pNext = &rendering;
  pipeline_info.stageCount = stage_count;
  pipeline_info.pStages = stages.data();
  pipeline_info.pVertexInputState = &vertex_input;
  pipeline_info.pInputAssemblyState = &input_assembly;
  pipeline_info.pViewportState = &viewport_state;
  pipeline_info.pRasterizationState = &raster;
  pipeline_info.pMultisampleState = &multisample;
  pipeline_info.pDepthStencilState = &depth_stencil;
  pipeline_info.pColorBlendState = &blend;
  pipeline_info.pDynamicState = &dynamic;
  pipeline_info.layout = pipe_layout;
  pipeline_info.renderPass = VK_NULL_HANDLE;

  VkPipeline pipeline = VK_NULL_HANDLE;
  const VkResult res = dfn.vkCreateGraphicsPipelines(device, vk_pipeline_cache_, 1, &pipeline_info,
                                                     nullptr, &pipeline);
  if (res != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: vkCreateGraphicsPipelines failed ({})", int(res));
    pipeline = VK_NULL_HANDLE;
  }
  return pipeline;
}

VkSampler PipelineCache::GetSampler(SamplerKey key) {
  const uint32_t fast_idx = ((key * 0x9E3779B1u) >> 24) & (kFastSamplerCacheSize - 1u);
  FastSamplerSlot& fast = fast_samplers_[fast_idx];
  if (fast.sampler != VK_NULL_HANDLE && fast.key == key) {
    return fast.sampler;
  }
  if (auto it = samplers_.find(key); it != samplers_.end()) {
    fast.key = key;
    fast.sampler = it->second;
    return it->second;
  }

  const uint32_t clamp_x = key & 7u;
  const uint32_t clamp_y = (key >> 3) & 7u;
  const uint32_t clamp_z = (key >> 6) & 7u;
  const uint32_t border_color = (key >> 9) & 3u;
  const bool mag_linear = ((key >> 11) & 1u) != 0u;
  const bool min_linear = ((key >> 12) & 1u) != 0u;
  const bool mip_linear = ((key >> 13) & 1u) != 0u;
  const bool mip_base_map = ((key >> 14) & 1u) != 0u;
  const uint32_t mip_min_level = (key >> 15) & 0xFu;
  const uint32_t aniso = (key >> 19) & 7u;

  static const VkSamplerAddressMode kAddressModeMap[] = {
      VK_SAMPLER_ADDRESS_MODE_REPEAT,
      VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
  };
  VkSamplerCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  info.magFilter = mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.minFilter = min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  info.addressModeU = kAddressModeMap[clamp_x];
  info.addressModeV = kAddressModeMap[clamp_y];
  info.addressModeW = kAddressModeMap[clamp_z];
  if (aniso > uint32_t(xenos::AnisoFilter::kMax_1_1) &&
      aniso != uint32_t(xenos::AnisoFilter::kUseFetchConst) &&
      vulkan_device_->properties().samplerAnisotropy) {
    info.anisotropyEnable = VK_TRUE;
    info.maxAnisotropy = std::min(
        float(uint32_t(1) << (aniso - uint32_t(xenos::AnisoFilter::kMax_1_1))),
        vulkan_device_->properties().maxSamplerAnisotropy);
  }
  info.minLod = float(mip_min_level);
  info.maxLod = mip_base_map ? info.minLod + 0.25f : VK_LOD_CLAMP_NONE;
  info.borderColor = border_color == uint32_t(xenos::BorderColor::k_ABGR_White)
                         ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                         : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  VkSampler sampler = VK_NULL_HANDLE;
  if (vulkan_device_->functions().vkCreateSampler(vulkan_device_->device(), &info, nullptr,
                                                  &sampler) != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: vkCreateSampler failed");
    return VK_NULL_HANDLE;
  }
  samplers_.emplace(key, sampler);
  fast.key = key;
  fast.sampler = sampler;
  return sampler;
}

}  // namespace ssx::native
