// ssx - D3DDevice shadow-register decoder for the native renderer (Milestone M1 part C).
//
// Xbox 360 d3d9 keeps raw big-endian Xenos registers inside the D3DDevice
// struct (docs/native-renderer.md §3.1). At draw time this decoder copies the
// relevant blocks into an SDK RegisterFile so the SDK's draw_util helpers
// (viewport, scissor, normalized depth/color state) can be reused as-is, and
// builds SpirvShaderTranslator::SystemConstants for the draw.

#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/device.h>

namespace ssx::native {

// D3DDevice byte offsets (verified against sub_823349A0 / sub_823358A0 /
// sub_82334860 register block flushes).
namespace dev_offsets {
constexpr uint32_t kVsFloatDirtyMask = 0;       // uint64_t, 1 bit per 4 vec4s (MSB = c0..c3)
constexpr uint32_t kPsFloatDirtyMask = 8;       // uint64_t, 1 bit per 4 vec4s (MSB = c0..c3)
constexpr uint32_t kFetchConstants = 1152;      // 0x4800, 192 dwords
constexpr uint32_t kVsFloatConstants = 1920;    // 0x4000, 256 x vec4 (4096 B)
constexpr uint32_t kPsFloatConstants = 6016;    // 0x4400, 256 x vec4 (4096 B)
constexpr uint32_t kBoolLoopConstants = 10112;  // 0x4900, 40 dwords
constexpr uint32_t kUserClipPlanes = 10272;     // 0x2388, 24 dwords
constexpr uint32_t kBlock2000 = 10368;          // 0x2000..0x200F, then 0x2080..0x2082
constexpr uint32_t kBlock2100 = 10444;          // 0x2100..0x2114
constexpr uint32_t kBlock2180 = 10528;          // 0x2180..0x2184
constexpr uint32_t kBlock2200 = 10548;          // 0x2200..0x220B
constexpr uint32_t kBlock2280 = 10596;          // 0x2280..0x2294
constexpr uint32_t kBlock2300 = 10680;          // 0x2300..0x2325
constexpr uint32_t kBlock2380 = 10832;          // 0x2380..0x2387
constexpr uint32_t kVertexDeclaration = 12240;
constexpr uint32_t kScissorEnable = 12288;
constexpr uint32_t kIndexBuffer = 12812;
constexpr uint32_t kRenderTarget0 = 12816;
constexpr uint32_t kDepthStencil = 12832;
constexpr uint32_t kStreamStrides = 12904;
constexpr uint32_t kViewport = 13024;  // float x, y, w, h, minz, maxz
constexpr uint32_t kScissorRect = 13052;
}  // namespace dev_offsets

struct SurfaceSize {
  uint32_t width = 0;
  uint32_t height = 0;
};

class StateDecoder {
 public:
  StateDecoder();

  rex::graphics::RegisterFile& regs() { return *regs_; }
  const rex::graphics::RegisterFile& regs() const { return *regs_; }

  // Copies shadow blocks (RB/PA/VGT/SQ/fetch/bool-loop/UCP) into host storage.
  void Load(uint8_t* base, uint32_t dev);
  // Lightweight subset needed only by ClearF / Resolve (RB + window/scissor/depth/color info).
  void LoadRenderTargetInfo(uint8_t* base, uint32_t dev);

  // Values the guest computes inside the suppressed draw call itself.
  void SetDrawRegisters(rex::graphics::xenos::PrimitiveType prim, bool index_32bit,
                        int32_t vertex_base_index, uint32_t sq_program_cntl,
                        uint32_t sq_context_misc, uint32_t sq_interpolator_cntl);

  // Host-endian fetch constants (32 x 6 dwords). Vertex fetch addresses may be
  // rewritten by the draw path before upload.
  std::array<uint32_t, 192>& fetch_constants() { return fetch_; }
  const std::array<uint32_t, 40>& bool_loop_constants() const { return bool_loop_; }

  rex::graphics::xenos::xe_gpu_vertex_fetch_t GetVertexFetch(uint32_t index) const;
  void SetVertexFetch(uint32_t index, const rex::graphics::xenos::xe_gpu_vertex_fetch_t& f);
  rex::graphics::xenos::xe_gpu_texture_fetch_t GetTextureFetch(uint32_t index) const;

  // D3DSurface size word at +36 (decoded like sub_82334860).
  static SurfaceSize ReadSurfaceSize(uint8_t* base, uint32_t surface_addr);

  struct SystemConstantInputs {
    bool primitive_polygonal = true;
    bool primitive_line = false;
    int32_t vertex_base_index = 0;
    uint32_t used_texture_mask = 0;
    uint32_t textures_resolution_scaled = 0;
    uint32_t draw_scale_x = 1;
    uint32_t draw_scale_y = 1;
    std::array<uint8_t, 32> texture_swizzled_signs{};
    std::array<uint16_t, 32> texture_host_swizzles{};
    bool image_view_format_swizzle = true;
    rex::graphics::draw_util::ViewportInfo viewport{};
    rex::graphics::reg::RB_DEPTHCONTROL normalized_depth_control{};
  };
  void BuildSystemConstants(const SystemConstantInputs& in,
                            rex::graphics::SpirvShaderTranslator::SystemConstants& out) const;

 private:
  void LoadBlock(uint8_t* base, uint32_t dev_offset, uint32_t first_register, uint32_t count);

  std::unique_ptr<rex::graphics::RegisterFile> regs_;
  std::array<uint32_t, 192> fetch_{};
  std::array<uint32_t, 40> bool_loop_{};
};

// Host formats used for guest EDRAM render targets.
VkFormat GetHostColorFormat(rex::graphics::xenos::ColorRenderTargetFormat format);
VkFormat GetHostDepthFormat(const rex::ui::vulkan::VulkanDevice* device,
                            rex::graphics::xenos::DepthRenderTargetFormat format);

}  // namespace ssx::native
