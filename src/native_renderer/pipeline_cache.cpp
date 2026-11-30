// ssx - Native Vulkan pipeline cache (Milestone M1 part C).

#include "native_renderer/pipeline_cache.h"

#include <array>

#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

namespace ssx::native {

namespace xenos = rex::graphics::xenos;
using rex::graphics::SpirvShaderTranslator;

PipelineCache::~PipelineCache() { Shutdown(); }

bool PipelineCache::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                               uint32_t shared_memory_binding_count) {
  vulkan_device_ = vulkan_device;
  shared_memory_binding_count_ = shared_memory_binding_count;
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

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

  return true;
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
  for (auto& [k, s] : samplers_) {
    dfn.vkDestroySampler(device, s, nullptr);
  }
  samplers_.clear();
  for (auto& [k, m] : shader_modules_) {
    if (m != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, m, nullptr);
    }
  }
  shader_modules_.clear();
  for (auto& [k, l] : pipeline_layouts_) {
    dfn.vkDestroyPipelineLayout(device, l.layout, nullptr);
  }
  pipeline_layouts_.clear();
  for (auto& [k, l] : texture_set_layouts_) {
    dfn.vkDestroyDescriptorSetLayout(device, l, nullptr);
  }
  texture_set_layouts_.clear();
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
  texture_set_layouts_.emplace(key, layout);
  return layout;
}

const PipelineLayoutEntry* PipelineCache::GetPipelineLayout(uint32_t textures_vertex,
                                                            uint32_t samplers_vertex,
                                                            uint32_t textures_pixel,
                                                            uint32_t samplers_pixel) {
  const uint64_t key = (uint64_t(textures_vertex) << 48) | (uint64_t(samplers_vertex) << 32) |
                       (uint64_t(textures_pixel) << 16) | uint64_t(samplers_pixel);
  if (auto it = pipeline_layouts_.find(key); it != pipeline_layouts_.end()) {
    return &it->second;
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
  auto [it, _] = pipeline_layouts_.emplace(key, entry);
  return &it->second;
}

VkShaderModule PipelineCache::GetShaderModule(std::span<const uint32_t> spirv) {
  if (spirv.empty()) {
    return VK_NULL_HANDLE;
  }
  if (auto it = shader_modules_.find(spirv.data()); it != shader_modules_.end()) {
    return it->second;
  }
  VkShaderModule module = rex::ui::vulkan::util::CreateShaderModule(
      vulkan_device_, spirv.data(), spirv.size_bytes());
  if (module == VK_NULL_HANDLE) {
    REXLOG_ERROR("PipelineCache: vkCreateShaderModule failed ({} words)", spirv.size());
  }
  shader_modules_.emplace(spirv.data(), module);
  return module;
}

VkPipeline PipelineCache::GetPipeline(const PipelineKey& key) {
  if (auto it = pipelines_.find(key); it != pipelines_.end()) {
    return it->second;
  }
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
  uint32_t stage_count = 0;
  stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[stage_count].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[stage_count].module = VkShaderModule(key.vertex_module);
  stages[stage_count].pName = "main";
  ++stage_count;
  if (key.fragment_module && !key.rasterizer_discard) {
    stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stage_count].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[stage_count].module = VkShaderModule(key.fragment_module);
    stages[stage_count].pName = "main";
    ++stage_count;
  }

  VkPipelineVertexInputStateCreateInfo vertex_input{};
  vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly{};
  input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly.topology = VkPrimitiveTopology(key.topology);
  input_assembly.primitiveRestartEnable = key.primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineViewportStateCreateInfo viewport_state{};
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.viewportCount = 1;
  viewport_state.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo raster{};
  raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  raster.depthClampEnable = key.depth_clamp ? VK_TRUE : VK_FALSE;
  raster.rasterizerDiscardEnable = key.rasterizer_discard ? VK_TRUE : VK_FALSE;
  raster.polygonMode = VkPolygonMode(key.polygon_mode);
  raster.cullMode = VkCullModeFlags(key.cull_mode);
  raster.frontFace = key.front_face_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  raster.depthBiasEnable = key.depth_format ? VK_TRUE : VK_FALSE;
  raster.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo multisample{};
  multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  multisample.rasterizationSamples = VkSampleCountFlagBits(key.samples);

  VkPipelineDepthStencilStateCreateInfo depth_stencil{};
  depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil.depthTestEnable = key.depth_test ? VK_TRUE : VK_FALSE;
  depth_stencil.depthWriteEnable = key.depth_write ? VK_TRUE : VK_FALSE;
  depth_stencil.depthCompareOp = VkCompareOp(key.depth_compare);
  depth_stencil.stencilTestEnable = key.stencil_test ? VK_TRUE : VK_FALSE;
  depth_stencil.front.failOp = VkStencilOp(key.stencil_front[0]);
  depth_stencil.front.passOp = VkStencilOp(key.stencil_front[1]);
  depth_stencil.front.depthFailOp = VkStencilOp(key.stencil_front[2]);
  depth_stencil.front.compareOp = VkCompareOp(key.stencil_front[3]);
  depth_stencil.back.failOp = VkStencilOp(key.stencil_back[0]);
  depth_stencil.back.passOp = VkStencilOp(key.stencil_back[1]);
  depth_stencil.back.depthFailOp = VkStencilOp(key.stencil_back[2]);
  depth_stencil.back.compareOp = VkCompareOp(key.stencil_back[3]);
  depth_stencil.maxDepthBounds = 1.0f;

  VkPipelineColorBlendAttachmentState blend_attachment{};
  blend_attachment.blendEnable = key.blend_enable ? VK_TRUE : VK_FALSE;
  blend_attachment.srcColorBlendFactor = VkBlendFactor(key.blend[0]);
  blend_attachment.dstColorBlendFactor = VkBlendFactor(key.blend[1]);
  blend_attachment.colorBlendOp = VkBlendOp(key.blend[2]);
  blend_attachment.srcAlphaBlendFactor = VkBlendFactor(key.blend[3]);
  blend_attachment.dstAlphaBlendFactor = VkBlendFactor(key.blend[4]);
  blend_attachment.alphaBlendOp = VkBlendOp(key.blend[5]);
  blend_attachment.colorWriteMask = key.color_write_mask;

  VkPipelineColorBlendStateCreateInfo blend{};
  blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  blend.attachmentCount = key.color_format ? 1u : 0u;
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

  const VkFormat color_format = VkFormat(key.color_format);
  VkPipelineRenderingCreateInfo rendering{};
  rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  rendering.colorAttachmentCount = key.color_format ? 1u : 0u;
  rendering.pColorAttachmentFormats = &color_format;
  rendering.depthAttachmentFormat = VkFormat(key.depth_format);
  rendering.stencilAttachmentFormat = VkFormat(key.depth_format);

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
  pipeline_info.layout = VkPipelineLayout(key.layout);
  pipeline_info.renderPass = VK_NULL_HANDLE;

  VkPipeline pipeline = VK_NULL_HANDLE;
  const VkResult res = dfn.vkCreateGraphicsPipelines(device, vk_pipeline_cache_, 1, &pipeline_info,
                                                     nullptr, &pipeline);
  if (res != VK_SUCCESS) {
    ++pipeline_failures_;
    REXLOG_ERROR("PipelineCache: vkCreateGraphicsPipelines failed ({})", int(res));
    pipeline = VK_NULL_HANDLE;
  }
  pipelines_.emplace(key, pipeline);
  return pipeline;
}

VkSampler PipelineCache::GetSampler(const SamplerKey& key) {
  if (auto it = samplers_.find(key); it != samplers_.end()) {
    return it->second;
  }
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
  info.magFilter = key.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.minFilter = key.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.mipmapMode = key.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  info.addressModeU = kAddressModeMap[key.clamp_x & 7];
  info.addressModeV = kAddressModeMap[key.clamp_y & 7];
  info.addressModeW = kAddressModeMap[key.clamp_z & 7];
  if (key.aniso > uint32_t(xenos::AnisoFilter::kMax_1_1) &&
      key.aniso != uint32_t(xenos::AnisoFilter::kUseFetchConst) &&
      vulkan_device_->properties().samplerAnisotropy) {
    info.anisotropyEnable = VK_TRUE;
    info.maxAnisotropy = std::min(
        float(uint32_t(1) << (key.aniso - uint32_t(xenos::AnisoFilter::kMax_1_1))),
        vulkan_device_->properties().maxSamplerAnisotropy);
  }
  info.minLod = float(key.mip_min_level);
  info.maxLod = key.mip_base_map ? info.minLod + 0.25f : VK_LOD_CLAMP_NONE;
  info.borderColor = key.border_color == uint32_t(xenos::BorderColor::k_ABGR_White)
                         ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                         : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  VkSampler sampler = VK_NULL_HANDLE;
  if (vulkan_device_->functions().vkCreateSampler(vulkan_device_->device(), &info, nullptr,
                                                  &sampler) != VK_SUCCESS) {
    REXLOG_ERROR("PipelineCache: vkCreateSampler failed");
    return VK_NULL_HANDLE;
  }
  samplers_.emplace(key, sampler);
  return sampler;
}

}  // namespace ssx::native
