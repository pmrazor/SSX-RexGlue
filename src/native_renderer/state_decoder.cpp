// ssx - D3DDevice shadow-register decoder for the native renderer (Milestone M1 part C).

#include "native_renderer/state_decoder.h"

#include <bit>
#include <cstring>

#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/system/xmemory.h>

namespace ssx::native {

namespace xenos = rex::graphics::xenos;
namespace reg = rex::graphics::reg;
using rex::graphics::SpirvShaderTranslator;

namespace {

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

}  // namespace

StateDecoder::StateDecoder() : regs_(std::make_unique<rex::graphics::RegisterFile>()) {}

void StateDecoder::LoadBlock(uint8_t* base, uint32_t dev_offset, uint32_t first_register,
                             uint32_t count) {
  const auto* src = rex::memory::GuestPtr<const uint32_t*>(base, dev_offset);
  uint32_t* dst = &regs_->values[first_register];
  rex::memory::copy_and_swap<uint32_t>(dst, src, count);
}

void StateDecoder::LoadRenderTargetInfo(uint8_t* base, uint32_t dev) {
  using namespace dev_offsets;
  LoadBlock(base, dev + kBlock2000, 0x2000, 16);
  LoadBlock(base, dev + kBlock2000 + 64, 0x2080, 3);
  LoadBlock(base, dev + kBlock2100, 0x2100, 21);
  LoadBlock(base, dev + kBlock2200, 0x2200, 12);
  regs_->values[rex::graphics::XE_GPU_REG_RB_MODECONTROL] =
      (regs_->values[rex::graphics::XE_GPU_REG_RB_MODECONTROL] & ~uint32_t(7)) |
      uint32_t(xenos::EdramMode::kColorDepth);
}

void StateDecoder::Load(uint8_t* base, uint32_t dev) {
  using namespace dev_offsets;
  LoadBlock(base, dev + kBlock2000, 0x2000, 16);
  LoadBlock(base, dev + kBlock2000 + 64, 0x2080, 3);
  LoadBlock(base, dev + kBlock2100, 0x2100, 21);
  LoadBlock(base, dev + kBlock2200, 0x2200, 12);
  LoadBlock(base, dev + kBlock2280, 0x2280, 21);
  LoadBlock(base, dev + kBlock2300, 0x2300, 9);
  LoadBlock(base, dev + kBlock2380, 0x2380, 8);
  const auto clip_cntl = regs_->Get<reg::PA_CL_CLIP_CNTL>();
  if (!clip_cntl.clip_disable && clip_cntl.ucp_ena != 0u) {
    LoadBlock(base, dev + kUserClipPlanes, 0x2388, 24);
  }
  rex::memory::copy_and_swap<uint32_t>(
      fetch_.data(), rex::memory::GuestPtr<const uint32_t*>(base, dev + kFetchConstants), 192);
  rex::memory::copy_and_swap<uint32_t>(
      bool_loop_.data(), rex::memory::GuestPtr<const uint32_t*>(base, dev + kBoolLoopConstants), 40);
  // The guest always renders in color+depth EDRAM mode for draws; resolves are
  // handled through the Resolve hook.
  regs_->values[rex::graphics::XE_GPU_REG_RB_MODECONTROL] =
      (regs_->values[rex::graphics::XE_GPU_REG_RB_MODECONTROL] & ~uint32_t(7)) |
      uint32_t(xenos::EdramMode::kColorDepth);
  // Standard SQ_VS_CONST / SQ_PS_CONST layout.
  regs_->values[rex::graphics::XE_GPU_REG_SQ_VS_CONST] = 0x000FF000u;
  regs_->values[rex::graphics::XE_GPU_REG_SQ_PS_CONST] = 0x000FF100u;
}

void StateDecoder::SetDrawRegisters(xenos::PrimitiveType prim, bool index_32bit,
                                    int32_t vertex_base_index, uint32_t sq_program_cntl,
                                    uint32_t sq_context_misc, uint32_t sq_interpolator_cntl) {
  reg::VGT_DRAW_INITIATOR init{};
  init.prim_type = prim;
  init.source_select = xenos::SourceSelect::kAutoIndex;
  init.index_size = index_32bit ? xenos::IndexFormat::kInt32 : xenos::IndexFormat::kInt16;
  regs_->values[rex::graphics::XE_GPU_REG_VGT_DRAW_INITIATOR] = init.value;
  regs_->values[rex::graphics::XE_GPU_REG_VGT_INDX_OFFSET] = uint32_t(vertex_base_index);
  regs_->values[rex::graphics::XE_GPU_REG_SQ_PROGRAM_CNTL] = sq_program_cntl;
  regs_->values[rex::graphics::XE_GPU_REG_SQ_CONTEXT_MISC] = sq_context_misc;
  regs_->values[rex::graphics::XE_GPU_REG_SQ_INTERPOLATOR_CNTL] = sq_interpolator_cntl;
  // Tessellation is never used by SSX.
  regs_->values[rex::graphics::XE_GPU_REG_VGT_OUTPUT_PATH_CNTL] = 0;
}

xenos::xe_gpu_vertex_fetch_t StateDecoder::GetVertexFetch(uint32_t index) const {
  xenos::xe_gpu_vertex_fetch_t f{};
  if (index < 96) {
    f.dword_0 = fetch_[index * 2u];
    f.dword_1 = fetch_[index * 2u + 1u];
  }
  return f;
}

void StateDecoder::SetVertexFetch(uint32_t index, const xenos::xe_gpu_vertex_fetch_t& f) {
  if (index < 96) {
    fetch_[index * 2u] = f.dword_0;
    fetch_[index * 2u + 1u] = f.dword_1;
  }
}

xenos::xe_gpu_texture_fetch_t StateDecoder::GetTextureFetch(uint32_t index) const {
  xenos::xe_gpu_texture_fetch_t f{};
  if (index < 32) {
    std::memcpy(&f, &fetch_[index * 6u], sizeof(f));
  }
  return f;
}

SurfaceSize StateDecoder::ReadSurfaceSize(uint8_t* base, uint32_t surface_addr) {
  SurfaceSize size;
  if (!base || surface_addr < 0x10000u) {
    return size;
  }
  const uint32_t word = LoadGuestU32(base, surface_addr + 36u);
  size.width = ((word >> 18) & 0x3FFFu) + 1u;
  size.height = ((word >> 3) & 0x7FFFu) + 1u;
  return size;
}

void StateDecoder::BuildSystemConstants(const SystemConstantInputs& in,
                                        SpirvShaderTranslator::SystemConstants& out) const {
  const rex::graphics::RegisterFile& regs = *regs_;
  std::memset(&out, 0, sizeof(out));

  auto pa_cl_clip_cntl = regs.Get<reg::PA_CL_CLIP_CNTL>();
  auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();

  uint32_t flags = 0;
  if (pa_cl_vte_cntl.vtx_xy_fmt) {
    flags |= SpirvShaderTranslator::kSysFlag_XYDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_z_fmt) {
    flags |= SpirvShaderTranslator::kSysFlag_ZDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_w0_fmt) {
    flags |= SpirvShaderTranslator::kSysFlag_WNotReciprocal;
  }
  if (in.primitive_polygonal) {
    flags |= SpirvShaderTranslator::kSysFlag_PrimitivePolygonal;
  }
  if (in.primitive_line) {
    flags |= SpirvShaderTranslator::kSysFlag_PrimitiveLine;
  }
  flags |= uint32_t(rb_surface_info.msaa_samples) << SpirvShaderTranslator::kSysFlag_MsaaSamples_Shift;
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= SpirvShaderTranslator::kSysFlag_DepthFloat24;
  }
  const xenos::CompareFunction alpha_test_function =
      rb_colorcontrol.alpha_test_enable ? rb_colorcontrol.alpha_func
                                        : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_test_function) << SpirvShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
    if (color_info.color_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
      flags |= SpirvShaderTranslator::kSysFlag_ConvertColor0ToGamma << i;
    }
    int32_t color_exp_bias = color_info.color_exp_bias;
    float scale;
    *reinterpret_cast<int32_t*>(&scale) = int32_t(0x3F800000) + (color_exp_bias << 23);
    out.color_exp_bias[i] = scale;
  }
  out.flags = flags;

  // Host-converted (little-endian) indices or auto-generated indices.
  out.vertex_index_endian = xenos::Endian::kNone;
  out.vertex_base_index = in.vertex_base_index;
  out.vertex_index_min = 0;
  const uint32_t max_index = regs[rex::graphics::XE_GPU_REG_VGT_MAX_VTX_INDX];
  out.vertex_index_max = max_index ? max_index : 0xFFFFFFu;
  out.vertex_index_min = std::min(regs[rex::graphics::XE_GPU_REG_VGT_MIN_VTX_INDX], out.vertex_index_max);

  if (!pa_cl_clip_cntl.clip_disable) {
    float* dst = out.user_clip_planes[0];
    uint32_t planes = pa_cl_clip_cntl.ucp_ena;
    uint32_t index;
    while (rex::bit_scan_forward(planes, &index)) {
      planes &= ~(uint32_t(1) << index);
      std::memcpy(dst, &regs.values[rex::graphics::XE_GPU_REG_PA_CL_UCP_0_X + index * 4], 4 * sizeof(float));
      dst += 4;
    }
  }

  for (uint32_t i = 0; i < 3; ++i) {
    out.ndc_scale[i] = in.viewport.ndc_scale[i];
    out.ndc_offset[i] = in.viewport.ndc_offset[i];
  }

  // Point sprites (unused by the menus, kept for completeness).
  auto pa_su_point_minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
  auto pa_su_point_size = regs.Get<reg::PA_SU_POINT_SIZE>();
  out.point_vertex_diameter_min = float(pa_su_point_minmax.min_size) * (2.0f / 16.0f);
  out.point_vertex_diameter_max = float(pa_su_point_minmax.max_size) * (2.0f / 16.0f);
  out.point_constant_diameter[0] = float(pa_su_point_size.width) * (2.0f / 16.0f);
  out.point_constant_diameter[1] = float(pa_su_point_size.height) * (2.0f / 16.0f);
  out.point_screen_diameter_to_ndc_radius[0] =
      float(std::max(in.draw_scale_x, uint32_t(1))) /
      float(std::max(in.viewport.xy_extent[0], uint32_t(1)));
  out.point_screen_diameter_to_ndc_radius[1] =
      float(std::max(in.draw_scale_y, uint32_t(1))) /
      float(std::max(in.viewport.xy_extent[1], uint32_t(1)));

  uint32_t textures_remaining = in.used_texture_mask;
  uint32_t texture_index;
  while (rex::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining &= ~(uint32_t(1) << texture_index);
    out.texture_swizzled_signs[texture_index >> 2] |=
        uint32_t(in.texture_swizzled_signs[texture_index]) << (8 * (texture_index & 3));
    if (!in.image_view_format_swizzle) {
      out.texture_swizzles[texture_index >> 1] |=
          uint32_t(in.texture_host_swizzles[texture_index] & 0xFFFu)
          << (12 * (texture_index & 1));
    }
  }
  out.textures_resolution_scaled = in.textures_resolution_scaled;

  out.alpha_test_reference = regs.Get<float>(rex::graphics::XE_GPU_REG_RB_ALPHA_REF);
  out.alpha_to_mask = rb_colorcontrol.alpha_to_mask_enable
                          ? (rb_colorcontrol.value >> 24) | (uint32_t(1) << 8)
                          : 0;

  out.tessellation_factor_range_min = regs.Get<float>(rex::graphics::XE_GPU_REG_VGT_HOS_MIN_TESS_LEVEL) + 1.0f;
  out.tessellation_factor_range_max = regs.Get<float>(rex::graphics::XE_GPU_REG_VGT_HOS_MAX_TESS_LEVEL) + 1.0f;
}

VkFormat GetHostColorFormat(xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_16_16:
      return VK_FORMAT_R16G16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      return VK_FORMAT_R16G16B16A16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return VK_FORMAT_R16G16_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      return VK_FORMAT_R32_SFLOAT;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return VK_FORMAT_R32G32_SFLOAT;
    default:
      return VK_FORMAT_R8G8B8A8_UNORM;
  }
}

VkFormat GetHostDepthFormat(const rex::ui::vulkan::VulkanDevice* device,
                            xenos::DepthRenderTargetFormat format) {
  if (format == xenos::DepthRenderTargetFormat::kD24S8 && device) {
    VkFormatProperties props{};
    device->vulkan_instance()->functions().vkGetPhysicalDeviceFormatProperties(
        device->physical_device(), VK_FORMAT_D24_UNORM_S8_UINT, &props);
    if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
      return VK_FORMAT_D24_UNORM_S8_UINT;
    }
  }
  return VK_FORMAT_D32_SFLOAT_S8_UINT;
}

}  // namespace ssx::native
