// ssx - Native Vulkan texture manager (Milestone M1 part B).

#include "native_renderer/texture_manager.h"
#include "native_renderer/gpu_timer.h"
#include "native_renderer/vk_extra_functions.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <utility>
#include <vector>

#include <rex/bit.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/ui/vulkan/util.h>
#include <xxh3.h>

REXCVAR_DEFINE_STRING(
    ssx_native_texture_dump, "", "SSX",
    "Directory to dump mip 0 of the first 64 distinct textures as PNGs in --ssx_renderer=native "
    "mode.");
// Defined in native_renderer.cpp; resolve dumping also reads textures back, so image creation
// must reserve TRANSFER_SRC usage for it.
REXCVAR_DECLARE(std::string, ssx_native_resolve_dump);

REXCVAR_DEFINE_BOOL(
    ssx_native_texture_watch, true, "SSX",
    "Detect CPU writes into cached native-renderer textures with physical-memory write watches. "
    "false falls back to rehashing guest memory of every cached texture once per frame (slow).");
REXCVAR_DEFINE_BOOL(ssx_native_texture_stats, false, "SSX",
                    "Log native texture validation stats (hashing, write-watch) once per second.");
REXCVAR_DEFINE_BOOL(
    ssx_native_texture_fetch_diag, false, "SSX",
    "Log one-shot diagnostics for native texture fetch constants that cannot be decoded (raw "
    "6 dwords, decoded fields, rejection reason, shader stage/slot and VS/PS hashes; up to 64 "
    "distinct constants) plus per-reason counts at shutdown.");

namespace ssx::native {

namespace load_shaders {
#include <rex/graphics/shaders/vulkan_spirv/texture_load_128bpb_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_16bpb_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_32bpb_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_64bpb_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_8bpb_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_bgrg8_rgb8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_ctx1_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_depth_float_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_depth_unorm_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxn_rg8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxt1_rgba8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxt3_rgba8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxt3a_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxt3aas1111_argb4_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxt5_rgba8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_dxt5a_r8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_gbgr8_rgb8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_snorm_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_snorm_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r16_snorm_float_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r16_unorm_float_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r4g4b4a4_a4r4g4b4_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r4g4b4a4_rgba8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r5g5b5a1_b5g5r5a1_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r5g6b5_b5g6r5_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_r5g6b5_rgba8_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_rg16_snorm_float_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_rg16_unorm_float_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_rgba16_snorm_float_cs.h>
#include <rex/graphics/shaders/vulkan_spirv/texture_load_rgba16_unorm_float_cs.h>
}  // namespace load_shaders

namespace {

using namespace rex::graphics;
using namespace rex::graphics::texture_load;

inline bool IsPlausibleGuestAddr(uint32_t addr) noexcept { return addr >= 0x10000u; }

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

constexpr VkComponentSwizzle ToVkComponentSwizzle(uint32_t texture_swizzle,
                                                  uint32_t component_index) noexcept {
  const auto swiz =
      xenos::XE_GPU_TEXTURE_SWIZZLE((texture_swizzle >> (3u * component_index)) & 0b111u);
  if (swiz == xenos::XE_GPU_TEXTURE_SWIZZLE(component_index)) {
    return VK_COMPONENT_SWIZZLE_IDENTITY;
  }
  switch (swiz) {
    case xenos::XE_GPU_TEXTURE_SWIZZLE_R:
      return VK_COMPONENT_SWIZZLE_R;
    case xenos::XE_GPU_TEXTURE_SWIZZLE_G:
      return VK_COMPONENT_SWIZZLE_G;
    case xenos::XE_GPU_TEXTURE_SWIZZLE_B:
      return VK_COMPONENT_SWIZZLE_B;
    case xenos::XE_GPU_TEXTURE_SWIZZLE_A:
      return VK_COMPONENT_SWIZZLE_A;
    case xenos::XE_GPU_TEXTURE_SWIZZLE_0:
      return VK_COMPONENT_SWIZZLE_ZERO;
    case xenos::XE_GPU_TEXTURE_SWIZZLE_1:
      return VK_COMPONENT_SWIZZLE_ONE;
    default:
      return VK_COMPONENT_SWIZZLE_IDENTITY;
  }
}

uint32_t GuestToHostSwizzle(uint32_t guest_swizzle, uint32_t host_format_swizzle) noexcept {
  uint32_t host_swizzle = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t guest_comp = (guest_swizzle >> (3u * i)) & 0b111u;
    uint32_t host_comp;
    if (guest_comp >= xenos::XE_GPU_TEXTURE_SWIZZLE_0) {
      host_comp = guest_comp & 0b101u;
    } else {
      host_comp = (host_format_swizzle >> (3u * guest_comp)) & 0b111u;
    }
    host_swizzle |= host_comp << (3u * i);
  }
  return host_swizzle;
}

uint64_t HashExtent(const uint8_t* ptr, uint32_t size, bool tiled, uint32_t full_limit,
                    uint64_t seed) noexcept {
  if (!tiled || size <= full_limit) {
    return uint64_t(XXH3_64bits_withSeed(ptr, size, seed));
  }
  // For large tiled textures, sample 256 B per 4 KiB page plus the tail so CPU
  // updates in interior pages (e.g. dynamic font/UI atlases) are detected.
  uint64_t h = seed;
  for (uint32_t off = 0; off < size; off += 4096u) {
    const uint32_t chunk = std::min<uint32_t>(256u, size - off);
    h = uint64_t(XXH3_64bits_withSeed(ptr + off, chunk, h));
  }
  if (size > 256u) {
    h = uint64_t(XXH3_64bits_withSeed(ptr + (size - 256u), 256u, h));
  }
  return h;
}

const char* DimensionShortName(xenos::DataDimension dim, uint32_t layers) noexcept {
  switch (dim) {
    case xenos::DataDimension::k1D:
      return "1D";
    case xenos::DataDimension::k2DOrStacked:
      return layers > 1u ? "2DA" : "2D";
    case xenos::DataDimension::k3D:
      return "3D";
    case xenos::DataDimension::kCube:
      return "Cube";
    default:
      return "Unk";
  }
}

std::string SanitizeFilenameToken(const char* s) {
  std::string out;
  if (!s) {
    return "unknown";
  }
  while (*s) {
    const char c = *s++;
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  return out;
}

inline uint8_t FloatToU8(float v) noexcept {
  if (!(v > 0.0f)) {
    return 0;
  }
  if (v >= 1.0f) {
    return 255;
  }
  return static_cast<uint8_t>(std::lround(v * 255.0f));
}

inline uint8_t Snorm8ToU8(int8_t v) noexcept {
  const float f = std::max(-1.0f, float(v) / 127.0f);
  return FloatToU8(f * 0.5f + 0.5f);
}

inline uint8_t Snorm16ToU8(int16_t v) noexcept {
  const float f = std::max(-1.0f, float(v) / 32767.0f);
  return FloatToU8(f * 0.5f + 0.5f);
}

inline float IeeeHalfToFloat(uint16_t h) noexcept {
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x3FFu;
  uint32_t out = 0;
  if (exp == 0u) {
    if (mant == 0u) {
      out = sign;
    } else {
      uint32_t m = mant;
      uint32_t e = 127u - 14u;
      while ((m & 0x400u) == 0u) {
        m <<= 1;
        --e;
      }
      m &= 0x3FFu;
      out = sign | (e << 23) | (m << 13);
    }
  } else if (exp == 0x1Fu) {
    out = sign | 0x7F800000u | (mant << 13);
  } else {
    out = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
  }
  return std::bit_cast<float>(out);
}

inline uint16_t ReadLe16(const uint8_t* p) noexcept {
  return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline uint32_t ReadLe32(const uint8_t* p) noexcept {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
         (uint32_t(p[3]) << 24);
}

void DecodeRgb565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
  const uint8_t r5 = uint8_t((c >> 11) & 0x1Fu);
  const uint8_t g6 = uint8_t((c >> 5) & 0x3Fu);
  const uint8_t b5 = uint8_t(c & 0x1Fu);
  r = uint8_t((r5 << 3) | (r5 >> 2));
  g = uint8_t((g6 << 2) | (g6 >> 4));
  b = uint8_t((b5 << 3) | (b5 >> 2));
}

void DecodeBc1ColorBlock(const uint8_t* blk, bool four_color_only, uint8_t out_rgba[16][4]) noexcept {
  const uint16_t c0 = ReadLe16(blk + 0);
  const uint16_t c1 = ReadLe16(blk + 2);
  const uint32_t idx = ReadLe32(blk + 4);

  uint8_t pal[4][4]{};
  DecodeRgb565(c0, pal[0][0], pal[0][1], pal[0][2]);
  pal[0][3] = 255;
  DecodeRgb565(c1, pal[1][0], pal[1][1], pal[1][2]);
  pal[1][3] = 255;

  if (four_color_only || c0 > c1) {
    for (int ch = 0; ch < 3; ++ch) {
      pal[2][ch] = uint8_t((2u * pal[0][ch] + pal[1][ch] + 1u) / 3u);
      pal[3][ch] = uint8_t((pal[0][ch] + 2u * pal[1][ch] + 1u) / 3u);
    }
    pal[2][3] = 255;
    pal[3][3] = 255;
  } else {
    for (int ch = 0; ch < 3; ++ch) {
      pal[2][ch] = uint8_t((uint32_t(pal[0][ch]) + pal[1][ch]) / 2u);
      pal[3][ch] = 0;
    }
    pal[2][3] = 255;
    pal[3][3] = 0;
  }

  for (uint32_t i = 0; i < 16; ++i) {
    const uint32_t code = (idx >> (2u * i)) & 0x3u;
    std::memcpy(out_rgba[i], pal[code], 4);
  }
}

void DecodeBc4AlphaBlock(const uint8_t* blk, uint8_t out_vals[16]) noexcept {
  const uint8_t a0 = blk[0];
  const uint8_t a1 = blk[1];
  uint8_t pal[8]{};
  pal[0] = a0;
  pal[1] = a1;
  if (a0 > a1) {
    for (int i = 1; i <= 6; ++i) {
      pal[1 + i] = uint8_t(((7 - i) * uint32_t(a0) + i * uint32_t(a1) + 3u) / 7u);
    }
  } else {
    for (int i = 1; i <= 4; ++i) {
      pal[1 + i] = uint8_t(((5 - i) * uint32_t(a0) + i * uint32_t(a1) + 2u) / 5u);
    }
    pal[6] = 0;
    pal[7] = 255;
  }

  uint64_t bits = 0;
  for (int i = 0; i < 6; ++i) {
    bits |= uint64_t(blk[2 + i]) << (8 * i);
  }
  for (int i = 0; i < 16; ++i) {
    out_vals[i] = pal[(bits >> (3 * i)) & 0x7u];
  }
}

bool DecodeReadbackToRgba8(VkFormat format, uint32_t width, uint32_t height,
                           const uint8_t* src_bytes, size_t src_byte_count,
                           uint32_t host_swizzle, std::vector<uint8_t>& rgba_out) {
  const size_t pixel_count = size_t(width) * size_t(height);
  rgba_out.resize(pixel_count * 4u);

  auto apply_swizzle = [host_swizzle](const uint8_t in[4], uint8_t out[4]) noexcept {
    for (uint32_t c = 0; c < 4; ++c) {
      const uint32_t sel = (host_swizzle >> (3u * c)) & 0b111u;
      if (sel < 4u) {
        out[c] = in[sel];
      } else if (sel == xenos::XE_GPU_TEXTURE_SWIZZLE_0) {
        out[c] = 0;
      } else {
        out[c] = 255;
      }
    }
  };

  auto emit_bc_blocks = [&](size_t block_bytes, auto&& decode_block) -> bool {
    const uint32_t bx = (width + 3u) / 4u;
    const uint32_t by = (height + 3u) / 4u;
    const size_t needed = size_t(bx) * size_t(by) * block_bytes;
    if (src_byte_count < needed) {
      return false;
    }
    uint8_t block_rgba[16][4];
    for (uint32_t ty = 0; ty < by; ++ty) {
      for (uint32_t tx = 0; tx < bx; ++tx) {
        const uint8_t* blk = src_bytes + (size_t(ty) * bx + tx) * block_bytes;
        decode_block(blk, block_rgba);
        for (uint32_t py = 0; py < 4; ++py) {
          const uint32_t y = ty * 4u + py;
          if (y >= height) {
            break;
          }
          for (uint32_t px = 0; px < 4; ++px) {
            const uint32_t x = tx * 4u + px;
            if (x >= width) {
              break;
            }
            const size_t dst_off = (size_t(y) * width + x) * 4u;
            apply_swizzle(block_rgba[py * 4u + px], &rgba_out[dst_off]);
          }
        }
      }
    }
    return true;
  };

  switch (format) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
      return emit_bc_blocks(8, [](const uint8_t* blk, uint8_t out[16][4]) {
        DecodeBc1ColorBlock(blk, false, out);
      });
    case VK_FORMAT_BC2_UNORM_BLOCK:
      return emit_bc_blocks(16, [](const uint8_t* blk, uint8_t out[16][4]) {
        DecodeBc1ColorBlock(blk + 8, true, out);
        for (int i = 0; i < 8; ++i) {
          const uint8_t b = blk[i];
          out[i * 2 + 0][3] = uint8_t((b & 0x0Fu) * 17u);
          out[i * 2 + 1][3] = uint8_t(((b >> 4) & 0x0Fu) * 17u);
        }
      });
    case VK_FORMAT_BC3_UNORM_BLOCK:
      return emit_bc_blocks(16, [](const uint8_t* blk, uint8_t out[16][4]) {
        uint8_t alpha[16];
        DecodeBc4AlphaBlock(blk, alpha);
        DecodeBc1ColorBlock(blk + 8, true, out);
        for (int i = 0; i < 16; ++i) {
          out[i][3] = alpha[i];
        }
      });
    case VK_FORMAT_BC4_UNORM_BLOCK:
      return emit_bc_blocks(8, [](const uint8_t* blk, uint8_t out[16][4]) {
        uint8_t r[16];
        DecodeBc4AlphaBlock(blk, r);
        for (int i = 0; i < 16; ++i) {
          out[i][0] = r[i];
          out[i][1] = 0;
          out[i][2] = 0;
          out[i][3] = 255;
        }
      });
    case VK_FORMAT_BC5_UNORM_BLOCK:
      return emit_bc_blocks(16, [](const uint8_t* blk, uint8_t out[16][4]) {
        uint8_t r[16], g[16];
        DecodeBc4AlphaBlock(blk, r);
        DecodeBc4AlphaBlock(blk + 8, g);
        for (int i = 0; i < 16; ++i) {
          out[i][0] = r[i];
          out[i][1] = g[i];
          out[i][2] = 0;
          out[i][3] = 255;
        }
      });
    default:
      break;
  }

  for (size_t i = 0; i < pixel_count; ++i) {
    uint8_t raw[4] = {0, 0, 0, 255};
    switch (format) {
      case VK_FORMAT_R8_UNORM:
        if (src_byte_count < pixel_count) return false;
        raw[0] = src_bytes[i];
        break;
      case VK_FORMAT_R8_SNORM:
        if (src_byte_count < pixel_count) return false;
        raw[0] = Snorm8ToU8(static_cast<int8_t>(src_bytes[i]));
        break;
      case VK_FORMAT_R8G8_UNORM:
        if (src_byte_count < pixel_count * 2u) return false;
        raw[0] = src_bytes[i * 2u + 0];
        raw[1] = src_bytes[i * 2u + 1];
        break;
      case VK_FORMAT_R8G8_SNORM:
        if (src_byte_count < pixel_count * 2u) return false;
        raw[0] = Snorm8ToU8(static_cast<int8_t>(src_bytes[i * 2u + 0]));
        raw[1] = Snorm8ToU8(static_cast<int8_t>(src_bytes[i * 2u + 1]));
        break;
      case VK_FORMAT_R8G8B8A8_UNORM:
        if (src_byte_count < pixel_count * 4u) return false;
        std::memcpy(raw, &src_bytes[i * 4u], 4);
        break;
      case VK_FORMAT_R8G8B8A8_SNORM:
        if (src_byte_count < pixel_count * 4u) return false;
        for (int c = 0; c < 4; ++c) {
          raw[c] = Snorm8ToU8(static_cast<int8_t>(src_bytes[i * 4u + c]));
        }
        break;
      case VK_FORMAT_R5G6B5_UNORM_PACK16: {
        if (src_byte_count < pixel_count * 2u) return false;
        const uint16_t v = ReadLe16(&src_bytes[i * 2u]);
        DecodeRgb565(v, raw[0], raw[1], raw[2]);
        break;
      }
      case VK_FORMAT_A1R5G5B5_UNORM_PACK16: {
        if (src_byte_count < pixel_count * 2u) return false;
        const uint16_t v = ReadLe16(&src_bytes[i * 2u]);
        const uint8_t r5 = uint8_t((v >> 10) & 0x1Fu);
        const uint8_t g5 = uint8_t((v >> 5) & 0x1Fu);
        const uint8_t b5 = uint8_t(v & 0x1Fu);
        raw[0] = uint8_t((r5 << 3) | (r5 >> 2));
        raw[1] = uint8_t((g5 << 3) | (g5 >> 2));
        raw[2] = uint8_t((b5 << 3) | (b5 >> 2));
        raw[3] = (v & 0x8000u) ? 255 : 0;
        break;
      }
      case VK_FORMAT_B4G4R4A4_UNORM_PACK16: {
        if (src_byte_count < pixel_count * 2u) return false;
        const uint16_t v = ReadLe16(&src_bytes[i * 2u]);
        raw[2] = uint8_t(((v >> 12) & 0xFu) * 17u);
        raw[1] = uint8_t(((v >> 8) & 0xFu) * 17u);
        raw[0] = uint8_t(((v >> 4) & 0xFu) * 17u);
        raw[3] = uint8_t((v & 0xFu) * 17u);
        break;
      }
      case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
        if (src_byte_count < pixel_count * 4u) return false;
        const uint32_t v = ReadLe32(&src_bytes[i * 4u]);
        raw[0] = uint8_t(((v & 0x3FFu) * 255u + 511u) / 1023u);
        raw[1] = uint8_t((((v >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
        raw[2] = uint8_t((((v >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
        raw[3] = uint8_t(((v >> 30) & 0x3u) * 85u);
        break;
      }
      case VK_FORMAT_R16_UNORM:
        if (src_byte_count < pixel_count * 2u) return false;
        raw[0] = uint8_t(ReadLe16(&src_bytes[i * 2u]) >> 8);
        break;
      case VK_FORMAT_R16_SNORM:
        if (src_byte_count < pixel_count * 2u) return false;
        raw[0] = Snorm16ToU8(static_cast<int16_t>(ReadLe16(&src_bytes[i * 2u])));
        break;
      case VK_FORMAT_R16_SFLOAT:
        if (src_byte_count < pixel_count * 2u) return false;
        raw[0] = FloatToU8(IeeeHalfToFloat(ReadLe16(&src_bytes[i * 2u])));
        break;
      case VK_FORMAT_R16G16_UNORM:
        if (src_byte_count < pixel_count * 4u) return false;
        raw[0] = uint8_t(ReadLe16(&src_bytes[i * 4u + 0]) >> 8);
        raw[1] = uint8_t(ReadLe16(&src_bytes[i * 4u + 2]) >> 8);
        break;
      case VK_FORMAT_R16G16_SNORM:
        if (src_byte_count < pixel_count * 4u) return false;
        raw[0] = Snorm16ToU8(static_cast<int16_t>(ReadLe16(&src_bytes[i * 4u + 0])));
        raw[1] = Snorm16ToU8(static_cast<int16_t>(ReadLe16(&src_bytes[i * 4u + 2])));
        break;
      case VK_FORMAT_R16G16_SFLOAT:
        if (src_byte_count < pixel_count * 4u) return false;
        raw[0] = FloatToU8(IeeeHalfToFloat(ReadLe16(&src_bytes[i * 4u + 0])));
        raw[1] = FloatToU8(IeeeHalfToFloat(ReadLe16(&src_bytes[i * 4u + 2])));
        break;
      case VK_FORMAT_R16G16B16A16_UNORM:
        if (src_byte_count < pixel_count * 8u) return false;
        for (int c = 0; c < 4; ++c) {
          raw[c] = uint8_t(ReadLe16(&src_bytes[i * 8u + c * 2]) >> 8);
        }
        break;
      case VK_FORMAT_R16G16B16A16_SNORM:
        if (src_byte_count < pixel_count * 8u) return false;
        for (int c = 0; c < 4; ++c) {
          raw[c] = Snorm16ToU8(static_cast<int16_t>(ReadLe16(&src_bytes[i * 8u + c * 2])));
        }
        break;
      case VK_FORMAT_R16G16B16A16_SFLOAT:
        if (src_byte_count < pixel_count * 8u) return false;
        for (int c = 0; c < 4; ++c) {
          raw[c] = FloatToU8(IeeeHalfToFloat(ReadLe16(&src_bytes[i * 8u + c * 2])));
        }
        break;
      case VK_FORMAT_R32_SFLOAT:
        if (src_byte_count < pixel_count * 4u) return false;
        raw[0] = FloatToU8(std::bit_cast<float>(ReadLe32(&src_bytes[i * 4u])));
        break;
      case VK_FORMAT_R32G32_SFLOAT:
        if (src_byte_count < pixel_count * 8u) return false;
        raw[0] = FloatToU8(std::bit_cast<float>(ReadLe32(&src_bytes[i * 8u + 0])));
        raw[1] = FloatToU8(std::bit_cast<float>(ReadLe32(&src_bytes[i * 8u + 4])));
        break;
      case VK_FORMAT_R32G32B32A32_SFLOAT:
        if (src_byte_count < pixel_count * 16u) return false;
        for (int c = 0; c < 4; ++c) {
          raw[c] = FloatToU8(std::bit_cast<float>(ReadLe32(&src_bytes[i * 16u + c * 4])));
        }
        break;
      default:
        return false;
    }
    apply_swizzle(raw, &rgba_out[i * 4u]);
  }
  return true;
}

uint32_t Crc32(const uint8_t* data, size_t len) noexcept {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {
      crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
    }
  }
  return ~crc;
}

void AppendBe32(std::vector<uint8_t>& dst, uint32_t v) {
  dst.push_back(uint8_t((v >> 24) & 0xFFu));
  dst.push_back(uint8_t((v >> 16) & 0xFFu));
  dst.push_back(uint8_t((v >> 8) & 0xFFu));
  dst.push_back(uint8_t(v & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& file_bytes, const char type[4],
                    const uint8_t* payload, size_t payload_size) {
  AppendBe32(file_bytes, uint32_t(payload_size));
  const size_t crc_start = file_bytes.size();
  file_bytes.insert(file_bytes.end(), type, type + 4);
  if (payload_size > 0) {
    file_bytes.insert(file_bytes.end(), payload, payload + payload_size);
  }
  const uint32_t crc = Crc32(file_bytes.data() + crc_start, 4 + payload_size);
  AppendBe32(file_bytes, crc);
}

bool WriteRgba8Png(const std::filesystem::path& path, uint32_t width, uint32_t height,
                   const uint8_t* rgba) {
  if (width == 0 || height == 0 || !rgba) {
    return false;
  }

  const size_t scanline_bytes = 1u + size_t(width) * 4u;
  const size_t raw_bytes_total = scanline_bytes * size_t(height);
  std::vector<uint8_t> raw(raw_bytes_total);
  for (uint32_t y = 0; y < height; ++y) {
    uint8_t* row = raw.data() + size_t(y) * scanline_bytes;
    row[0] = 0;  // Filter type 0 (None)
    std::memcpy(row + 1, rgba + size_t(y) * width * 4u, size_t(width) * 4u);
  }

  // Uncompressed zlib stream (CMF=0x78, FLG=0x01) + stored DEFLATE blocks.
  std::vector<uint8_t> zlib_data;
  zlib_data.reserve(2u + raw_bytes_total + (raw_bytes_total / 65535u + 1u) * 5u + 4u);
  zlib_data.push_back(0x78);
  zlib_data.push_back(0x01);

  uint32_t s1 = 1u;
  uint32_t s2 = 0u;
  constexpr uint32_t kAdlerMod = 65521u;
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t chunk = std::min<size_t>(raw.size() - pos, 65535u);
    const bool is_last = (pos + chunk == raw.size());
    const uint16_t len = uint16_t(chunk);
    const uint16_t nlen = uint16_t(~len);
    zlib_data.push_back(is_last ? 0x01 : 0x00);
    zlib_data.push_back(uint8_t(len & 0xFFu));
    zlib_data.push_back(uint8_t((len >> 8) & 0xFFu));
    zlib_data.push_back(uint8_t(nlen & 0xFFu));
    zlib_data.push_back(uint8_t((nlen >> 8) & 0xFFu));
    zlib_data.insert(zlib_data.end(), raw.begin() + pos, raw.begin() + pos + chunk);
    for (size_t i = 0; i < chunk; ++i) {
      s1 = (s1 + raw[pos + i]) % kAdlerMod;
      s2 = (s2 + s1) % kAdlerMod;
    }
    pos += chunk;
  }
  AppendBe32(zlib_data, (s2 << 16) | s1);

  std::vector<uint8_t> png;
  png.reserve(64 + zlib_data.size());
  static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  png.insert(png.end(), kSig, kSig + 8);

  uint8_t ihdr[13]{};
  ihdr[0] = uint8_t((width >> 24) & 0xFFu);
  ihdr[1] = uint8_t((width >> 16) & 0xFFu);
  ihdr[2] = uint8_t((width >> 8) & 0xFFu);
  ihdr[3] = uint8_t(width & 0xFFu);
  ihdr[4] = uint8_t((height >> 24) & 0xFFu);
  ihdr[5] = uint8_t((height >> 16) & 0xFFu);
  ihdr[6] = uint8_t((height >> 8) & 0xFFu);
  ihdr[7] = uint8_t(height & 0xFFu);
  ihdr[8] = 8;  // Bit depth
  ihdr[9] = 6;  // Color type: RGBA
  ihdr[10] = 0;
  ihdr[11] = 0;
  ihdr[12] = 0;
  AppendPngChunk(png, "IHDR", ihdr, sizeof(ihdr));
  AppendPngChunk(png, "IDAT", zlib_data.data(), zlib_data.size());
  AppendPngChunk(png, "IEND", nullptr, 0);

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  out.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
  return out.good();
}

// Rough upper bound of the guest bytes actually addressed by the base level of a texture,
// from its dimensions, pitch, format and depth / layer count. Used only for a one-time
// sanity check of texture_util::GetGuestTextureLayout's extents - deliberately generous
// (both width and pitch, tile alignment) so legitimate sub-rectangle textures and linear
// volume textures (whose rows are 256-byte aligned) never trigger it.
uint64_t EstimateGuestBaseUpperBoundBytes(const TextureKey& key, const FormatInfo& format_info) {
  const uint32_t block_w = std::max(format_info.block_width, UINT32_C(1));
  const uint32_t block_h = std::max(format_info.block_height, UINT32_C(1));
  const uint32_t bytes_per_block = format_info.bytes_per_block();
  if (bytes_per_block == 0u) {
    return 0;
  }
  uint32_t row_texels = key.GetWidth();
  if (!key.tiled) {
    // Linear rows are pitch-aligned; the guest may use a sub-rectangle of a larger surface.
    row_texels = std::max(row_texels, uint32_t(key.pitch) << 5);
  }
  uint32_t blocks_x = rex::align(row_texels, block_w) / block_w;
  uint32_t blocks_y = rex::align(key.GetHeight(), block_h) / block_h;
  if (key.tiled) {
    blocks_x = rex::align(blocks_x, xenos::kTextureTileWidthHeight);
    blocks_y = rex::align(blocks_y, xenos::kTextureTileWidthHeight);
  }
  uint64_t slices;
  switch (key.dimension) {
    case xenos::DataDimension::k2DOrStacked:
    case xenos::DataDimension::k3D:
      slices = key.GetDepthOrArraySize();
      break;
    case xenos::DataDimension::kCube:
      slices = 6u;
      break;
    default:
      slices = 1u;
      break;
  }
  return uint64_t(blocks_x) * blocks_y * slices * bytes_per_block;
}

}  // namespace

TextureManager::~TextureManager() { Shutdown(); }

bool TextureManager::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                                rex::ui::vulkan::VulkanSubmissionTracker* submission_tracker,
                                uint32_t resolution_scale) {
  if (initialized_) {
    return true;
  }
  if (!vulkan_device || !submission_tracker) {
    return false;
  }

  vulkan_device_ = vulkan_device;
  submission_tracker_ = submission_tracker;
  resolution_scale_ = std::clamp(resolution_scale, 1u, 3u);

  const std::string dump_path = REXCVAR_GET(ssx_native_texture_dump);
  dump_enabled_ = !dump_path.empty();
  readback_enabled_ = dump_enabled_ || !REXCVAR_GET(ssx_native_resolve_dump).empty();
  dump_dir_ = dump_enabled_ ? std::filesystem::path(dump_path) : std::filesystem::path{};

  vma_allocator_ = rex::ui::vulkan::CreateVmaAllocator(vulkan_device_, true);
  if (vma_allocator_ == VK_NULL_HANDLE) {
    REXLOG_ERROR("TextureManager: Failed to create VmaAllocator");
    return false;
  }

  upload_buffer_pool_ = std::make_unique<rex::ui::vulkan::VulkanUploadBufferPool>(
      vulkan_device_, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kUploadPoolPageSize);

  if (!InitHostFormatTable()) {
    Shutdown();
    return false;
  }
  if (!InitLoadPipelines()) {
    Shutdown();
    return false;
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  for (UploadCommandSlot& slot : upload_slots_) {
    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool_info.queueFamilyIndex = vulkan_device_->queue_family_graphics_compute();
    if (dfn.vkCreateCommandPool(device, &pool_info, nullptr, &slot.pool) != VK_SUCCESS) {
      REXLOG_ERROR("TextureManager: Failed to create upload command pool");
      Shutdown();
      return false;
    }

    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = slot.pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    if (dfn.vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd) != VK_SUCCESS) {
      REXLOG_ERROR("TextureManager: Failed to allocate upload command buffer");
      Shutdown();
      return false;
    }
    slot.submission_index = 0;
  }

  initialized_ = true;
  REXLOG_INFO("TextureManager: Initialized (scale={}x, dump_dir='{}')", resolution_scale_,
              dump_enabled_ ? dump_dir_.string() : "<disabled>");
  return true;
}

void TextureManager::Shutdown() {
  watcher_ = nullptr;
  use_texture_watch_ = false;
  if (!vulkan_device_) {
    return;
  }

  if (submission_tracker_) {
    submission_tracker_->AwaitAllSubmissionsCompletion();
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  for (auto& [key, entry] : textures_) {
    DestroyEntryResources(entry);
  }
  textures_.clear();
  fast_resolve_.fill({});

  for (DeferredDestroyBuffer& buf : deferred_destroy_buffers_) {
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, buf.buffer);
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, buf.memory);
  }
  deferred_destroy_buffers_.clear();
  for (DeferredDestroyImage& img : deferred_destroy_images_) {
    for (VkImageView view : img.views) {
      if (view != VK_NULL_HANDLE) {
        dfn.vkDestroyImageView(device, view, nullptr);
      }
    }
    if (vma_allocator_ != VK_NULL_HANDLE && img.image != VK_NULL_HANDLE) {
      vmaDestroyImage(vma_allocator_, img.image, img.allocation);
    }
  }
  deferred_destroy_images_.clear();
  pending_desc_frees_.clear();

  if (readback_mapped_ && readback_buffer_memory_ != VK_NULL_HANDLE) {
    dfn.vkUnmapMemory(device, readback_buffer_memory_);
    readback_mapped_ = nullptr;
  }
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, readback_buffer_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, readback_buffer_memory_);
  readback_buffer_memory_type_ = UINT32_MAX;
  readback_buffer_size_ = 0;

  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, scratch_buffer_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, scratch_buffer_memory_);
  scratch_buffer_size_ = 0;

  upload_buffer_pool_.reset();

  for (VkPipeline& p : load_pipelines_) {
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, p);
  }
  load_desc_pool_.reset();
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                              load_pipeline_layout_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                              load_ssbo_desc_layout_);

  for (UploadCommandSlot& slot : upload_slots_) {
    slot.cmd = VK_NULL_HANDLE;
    slot.submission_index = 0;
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyCommandPool, device, slot.pool);
  }

  if (vma_allocator_ != VK_NULL_HANDLE) {
    vmaDestroyAllocator(vma_allocator_);
    vma_allocator_ = VK_NULL_HANDLE;
  }

  vulkan_device_ = nullptr;
  submission_tracker_ = nullptr;
  initialized_ = false;
}

bool TextureManager::InitHostFormatTable() {
  using namespace rex::graphics::vulkan;
  for (size_t i = 0; i < host_formats_.size(); ++i) {
    host_formats_[i] = kBestTextureHostFormats[i];
  }

  const auto& ifn = vulkan_device_->vulkan_instance()->functions();
  const VkPhysicalDevice phys = vulkan_device_->physical_device();
  constexpr VkFormatFeatureFlags kLinearFilterFeatures =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

  VkFormatProperties r16_unorm_props{}, r16_snorm_props{};
  VkFormatProperties rg16_unorm_props{}, rg16_snorm_props{};
  VkFormatProperties rgba16_unorm_props{}, rgba16_snorm_props{}, rgba16_sfloat_props{};
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16_UNORM, &r16_unorm_props);
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16_SNORM, &r16_snorm_props);
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16G16_UNORM, &rg16_unorm_props);
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16G16_SNORM, &rg16_snorm_props);
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16G16B16A16_UNORM, &rgba16_unorm_props);
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16G16B16A16_SNORM, &rgba16_snorm_props);
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16G16B16A16_SFLOAT,
                                          &rgba16_sfloat_props);

  VkFormatProperties fmt_props{};

  auto& host_gbgr = host_formats_[uint32_t(xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_G8B8G8R8_422_UNORM, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_gbgr.format_unsigned.load_shader = kLoadShaderIndexGBGR8ToRGB8;
    host_gbgr.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_gbgr.format_unsigned.block_compressed = false;
    host_gbgr.unsigned_signed_compatible = false;
  }

  auto& host_bgrg = host_formats_[uint32_t(xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_B8G8R8G8_422_UNORM, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_bgrg.format_unsigned.load_shader = kLoadShaderIndexBGRG8ToRGB8;
    host_bgrg.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_bgrg.format_unsigned.block_compressed = false;
    host_bgrg.unsigned_signed_compatible = false;
  }

  auto& host_565 = host_formats_[uint32_t(xenos::TextureFormat::k_5_6_5)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R5G6B5_UNORM_PACK16, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_565.format_unsigned.load_shader = kLoadShaderIndexR5G6B5ToRGBA8;
    host_565.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_565.format_unsigned.block_compressed = false;
    host_565.unsigned_signed_compatible = false;
  }

  auto& host_4444 = host_formats_[uint32_t(xenos::TextureFormat::k_4_4_4_4)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_B4G4R4A4_UNORM_PACK16, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_4444.format_unsigned.load_shader = kLoadShaderIndexRGBA4ToRGBA8;
    host_4444.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_4444.format_unsigned.block_compressed = false;
    host_4444.unsigned_signed_compatible = false;
  }

  const bool rgba16_norm_filterable =
      (rgba16_unorm_props.optimalTilingFeatures & kLinearFilterFeatures) ==
          kLinearFilterFeatures &&
      (rgba16_snorm_props.optimalTilingFeatures & kLinearFilterFeatures) == kLinearFilterFeatures;
  const bool rgba16_float_filterable =
      (rgba16_sfloat_props.optimalTilingFeatures & kLinearFilterFeatures) == kLinearFilterFeatures;
  if (!rgba16_norm_filterable) {
    if (!rgba16_float_filterable) {
      REXLOG_ERROR("TextureManager: Neither RGBA16 norm nor sfloat is linearly filterable");
      return false;
    }
    constexpr std::array<xenos::TextureFormat, 4> k10_11_11_Formats = {
        xenos::TextureFormat::k_10_11_11,
        xenos::TextureFormat::k_11_11_10,
        xenos::TextureFormat::k_10_11_11_AS_16_16_16_16,
        xenos::TextureFormat::k_11_11_10_AS_16_16_16_16,
    };
    for (xenos::TextureFormat fmt : k10_11_11_Formats) {
      auto& pair = host_formats_[uint32_t(fmt)];
      pair.format_unsigned.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      pair.format_signed.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      pair.unsigned_signed_compatible = false;
    }
  }

  auto& host_dxt1 = host_formats_[uint32_t(xenos::TextureFormat::k_DXT1)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_dxt1.format_unsigned.load_shader = kLoadShaderIndexDXT1ToRGBA8;
    host_dxt1.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_dxt1.format_unsigned.block_compressed = false;
    host_formats_[uint32_t(xenos::TextureFormat::k_DXT1_AS_16_16_16_16)] = host_dxt1;
  }

  auto& host_dxt2_3 = host_formats_[uint32_t(xenos::TextureFormat::k_DXT2_3)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_BC2_UNORM_BLOCK, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_dxt2_3.format_unsigned.load_shader = kLoadShaderIndexDXT3ToRGBA8;
    host_dxt2_3.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_dxt2_3.format_unsigned.block_compressed = false;
    host_formats_[uint32_t(xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16)] = host_dxt2_3;
  }

  auto& host_dxt4_5 = host_formats_[uint32_t(xenos::TextureFormat::k_DXT4_5)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_BC3_UNORM_BLOCK, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_dxt4_5.format_unsigned.load_shader = kLoadShaderIndexDXT5ToRGBA8;
    host_dxt4_5.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_dxt4_5.format_unsigned.block_compressed = false;
    host_formats_[uint32_t(xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16)] = host_dxt4_5;
  }

  auto& host_dxn = host_formats_[uint32_t(xenos::TextureFormat::k_DXN)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_BC5_UNORM_BLOCK, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_dxn.format_unsigned.load_shader = kLoadShaderIndexDXNToRG8;
    host_dxn.format_unsigned.format = VK_FORMAT_R8G8_UNORM;
    host_dxn.format_unsigned.block_compressed = false;
  }

  auto& host_dxt5a = host_formats_[uint32_t(xenos::TextureFormat::k_DXT5A)];
  ifn.vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_BC4_UNORM_BLOCK, &fmt_props);
  if ((fmt_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_dxt5a.format_unsigned.load_shader = kLoadShaderIndexDXT5AToR8;
    host_dxt5a.format_unsigned.format = VK_FORMAT_R8_UNORM;
    host_dxt5a.format_unsigned.block_compressed = false;
  }

  constexpr std::array<xenos::TextureFormat, 19> kSignedDisabled = {
      xenos::TextureFormat::k_1_5_5_5,
      xenos::TextureFormat::k_5_6_5,
      xenos::TextureFormat::k_6_5_5,
      xenos::TextureFormat::k_2_10_10_10,
      xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP,
      xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP,
      xenos::TextureFormat::k_4_4_4_4,
      xenos::TextureFormat::k_DXT1,
      xenos::TextureFormat::k_DXT2_3,
      xenos::TextureFormat::k_DXT4_5,
      xenos::TextureFormat::k_DXN,
      xenos::TextureFormat::k_DXT5A,
      xenos::TextureFormat::k_CTX1,
      xenos::TextureFormat::k_DXT1_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16,
      xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT3A,
      xenos::TextureFormat::k_DXT3A_AS_1_1_1_1,
  };
  for (xenos::TextureFormat fmt : kSignedDisabled) {
    auto& pair = host_formats_[uint32_t(fmt)];
    pair.format_signed.load_shader = kLoadShaderIndexUnknown;
    pair.format_signed.format = VK_FORMAT_UNDEFINED;
    pair.format_signed.linear_filterable = false;
    pair.unsigned_signed_compatible = false;
  }

  auto& host_16 = host_formats_[uint32_t(xenos::TextureFormat::k_16)];
  if ((r16_unorm_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_16.format_unsigned.load_shader = kLoadShaderIndexR16UNormToFloat;
    host_16.format_unsigned.format = VK_FORMAT_R16_SFLOAT;
  }
  if ((r16_snorm_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_16.format_signed.load_shader = kLoadShaderIndexR16SNormToFloat;
    host_16.format_signed.format = VK_FORMAT_R16_SFLOAT;
  }
  host_16.unsigned_signed_compatible =
      (host_16.format_unsigned.format == VK_FORMAT_R16_UNORM &&
       host_16.format_signed.format == VK_FORMAT_R16_SNORM) ||
      (host_16.format_unsigned.format == VK_FORMAT_R16_SFLOAT &&
       host_16.format_signed.format == VK_FORMAT_R16_SFLOAT);

  auto& host_16_16 = host_formats_[uint32_t(xenos::TextureFormat::k_16_16)];
  if ((rg16_unorm_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_16_16.format_unsigned.load_shader = kLoadShaderIndexRG16UNormToFloat;
    host_16_16.format_unsigned.format = VK_FORMAT_R16G16_SFLOAT;
  }
  if ((rg16_snorm_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_16_16.format_signed.load_shader = kLoadShaderIndexRG16SNormToFloat;
    host_16_16.format_signed.format = VK_FORMAT_R16G16_SFLOAT;
  }
  host_16_16.unsigned_signed_compatible =
      (host_16_16.format_unsigned.format == VK_FORMAT_R16G16_UNORM &&
       host_16_16.format_signed.format == VK_FORMAT_R16G16_SNORM) ||
      (host_16_16.format_unsigned.format == VK_FORMAT_R16G16_SFLOAT &&
       host_16_16.format_signed.format == VK_FORMAT_R16G16_SFLOAT);

  auto& host_16x4 = host_formats_[uint32_t(xenos::TextureFormat::k_16_16_16_16)];
  if ((rgba16_unorm_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_16x4.format_unsigned.load_shader = kLoadShaderIndexRGBA16UNormToFloat;
    host_16x4.format_unsigned.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  if ((rgba16_snorm_props.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_16x4.format_signed.load_shader = kLoadShaderIndexRGBA16SNormToFloat;
    host_16x4.format_signed.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  host_16x4.unsigned_signed_compatible =
      (host_16x4.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM &&
       host_16x4.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM) ||
      (host_16x4.format_unsigned.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
       host_16x4.format_signed.format == VK_FORMAT_R16G16B16A16_SFLOAT);

  for (auto& pair : host_formats_) {
    auto finalize_half = [&](TextureHostFormat& fmt) {
      if (fmt.format == VK_FORMAT_UNDEFINED) {
        fmt.load_shader = kLoadShaderIndexUnknown;
      }
      if (fmt.load_shader == kLoadShaderIndexUnknown) {
        fmt.format = VK_FORMAT_UNDEFINED;
        fmt.linear_filterable = false;
        return;
      }
      ifn.vkGetPhysicalDeviceFormatProperties(phys, fmt.format, &fmt_props);
      if (fmt_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
        fmt.linear_filterable =
            (fmt_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) !=
            0;
      } else {
        fmt.format = VK_FORMAT_UNDEFINED;
        fmt.load_shader = kLoadShaderIndexUnknown;
        fmt.linear_filterable = false;
      }
    };
    finalize_half(pair.format_unsigned);
    finalize_half(pair.format_signed);
    if (pair.format_unsigned.format != VK_FORMAT_UNDEFINED &&
        pair.format_signed.format != VK_FORMAT_UNDEFINED) {
      if (pair.format_unsigned.load_shader == pair.format_signed.load_shader) {
        if (pair.format_unsigned.format == pair.format_signed.format) {
          pair.unsigned_signed_compatible = true;
        }
      } else {
        pair.unsigned_signed_compatible = false;
      }
      if (pair.unsigned_signed_compatible &&
          pair.format_unsigned.block_compressed != pair.format_signed.block_compressed) {
        pair.unsigned_signed_compatible = false;
      }
    } else {
      pair.unsigned_signed_compatible = false;
    }
  }
  return true;
}

bool TextureManager::InitLoadPipelines() {
  using namespace rex::graphics::vulkan;
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  VkDescriptorSetLayoutBinding ssbo_binding{};
  ssbo_binding.binding = 0;
  ssbo_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  ssbo_binding.descriptorCount = 1;
  ssbo_binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

  VkDescriptorSetLayoutCreateInfo set_layout_info{};
  set_layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  set_layout_info.bindingCount = 1;
  set_layout_info.pBindings = &ssbo_binding;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr,
                                      &load_ssbo_desc_layout_) != VK_SUCCESS) {
    REXLOG_ERROR("TextureManager: Failed to create load descriptor set layout");
    return false;
  }

  const VkDescriptorSetLayout layouts[2] = {load_ssbo_desc_layout_, load_ssbo_desc_layout_};
  VkPushConstantRange push_range{};
  push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push_range.offset = 0;
  push_range.size = sizeof(LoadConstants);

  VkPipelineLayoutCreateInfo pl_info{};
  pl_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pl_info.setLayoutCount = 2;
  pl_info.pSetLayouts = layouts;
  pl_info.pushConstantRangeCount = 1;
  pl_info.pPushConstantRanges = &push_range;
  if (dfn.vkCreatePipelineLayout(device, &pl_info, nullptr, &load_pipeline_layout_) != VK_SUCCESS) {
    REXLOG_ERROR("TextureManager: Failed to create load pipeline layout");
    return false;
  }

  VkDescriptorPoolSize pool_size{};
  pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  pool_size.descriptorCount = 1;
  load_desc_pool_ = std::make_unique<rex::ui::vulkan::SingleLayoutDescriptorSetPool>(
      vulkan_device_, 64, 1, &pool_size, load_ssbo_desc_layout_);

  bool needed[kLoadShaderCount] = {};
  auto mark_pair = [&](const TextureHostFormatPair& pair) {
    if (pair.format_unsigned.load_shader != kLoadShaderIndexUnknown) {
      needed[pair.format_unsigned.load_shader] = true;
    }
    if (pair.format_signed.load_shader != kLoadShaderIndexUnknown) {
      needed[pair.format_signed.load_shader] = true;
    }
  };
  for (const auto& pair : host_formats_) {
    mark_pair(pair);
  }
  mark_pair(kTextureHostFormatGBGRUnaligned);
  mark_pair(kTextureHostFormatBGRGUnaligned);
  mark_pair(kTextureHostFormatDXT1Unaligned);
  mark_pair(kTextureHostFormatDXT2_3Unaligned);
  mark_pair(kTextureHostFormatDXT4_5Unaligned);
  mark_pair(kTextureHostFormatDXNUnaligned);
  mark_pair(kTextureHostFormatDXT5AUnaligned);
  // Two-pass float conversion shaders for 10_11_11 / 11_11_10 fallback on devices
  // without linearly-filterable R16G16B16A16_UNORM / SNORM.
  needed[kLoadShaderIndexRGBA16UNormToFloat] = true;
  needed[kLoadShaderIndexRGBA16SNormToFloat] = true;

  std::pair<const uint32_t*, size_t> code[kLoadShaderCount]{};
  code[kLoadShaderIndex8bpb] = {load_shaders::texture_load_8bpb_cs,
                                sizeof(load_shaders::texture_load_8bpb_cs)};
  code[kLoadShaderIndex16bpb] = {load_shaders::texture_load_16bpb_cs,
                                 sizeof(load_shaders::texture_load_16bpb_cs)};
  code[kLoadShaderIndex32bpb] = {load_shaders::texture_load_32bpb_cs,
                                 sizeof(load_shaders::texture_load_32bpb_cs)};
  code[kLoadShaderIndex64bpb] = {load_shaders::texture_load_64bpb_cs,
                                 sizeof(load_shaders::texture_load_64bpb_cs)};
  code[kLoadShaderIndex128bpb] = {load_shaders::texture_load_128bpb_cs,
                                  sizeof(load_shaders::texture_load_128bpb_cs)};
  code[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] = {
      load_shaders::texture_load_r5g5b5a1_b5g5r5a1_cs,
      sizeof(load_shaders::texture_load_r5g5b5a1_b5g5r5a1_cs)};
  code[kLoadShaderIndexR5G6B5ToB5G6R5] = {load_shaders::texture_load_r5g6b5_b5g6r5_cs,
                                           sizeof(load_shaders::texture_load_r5g6b5_b5g6r5_cs)};
  code[kLoadShaderIndexR5G6B5ToRGBA8] = {load_shaders::texture_load_r5g6b5_rgba8_cs,
                                         sizeof(load_shaders::texture_load_r5g6b5_rgba8_cs)};
  code[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] = {
      load_shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs,
      sizeof(load_shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs)};
  code[kLoadShaderIndexRGBA4ToARGB4] = {load_shaders::texture_load_r4g4b4a4_a4r4g4b4_cs,
                                        sizeof(load_shaders::texture_load_r4g4b4a4_a4r4g4b4_cs)};
  code[kLoadShaderIndexRGBA4ToRGBA8] = {load_shaders::texture_load_r4g4b4a4_rgba8_cs,
                                        sizeof(load_shaders::texture_load_r4g4b4a4_rgba8_cs)};
  code[kLoadShaderIndexGBGR8ToRGB8] = {load_shaders::texture_load_gbgr8_rgb8_cs,
                                       sizeof(load_shaders::texture_load_gbgr8_rgb8_cs)};
  code[kLoadShaderIndexBGRG8ToRGB8] = {load_shaders::texture_load_bgrg8_rgb8_cs,
                                       sizeof(load_shaders::texture_load_bgrg8_rgb8_cs)};
  code[kLoadShaderIndexR10G11B11ToRGBA16] = {
      load_shaders::texture_load_r10g11b11_rgba16_cs,
      sizeof(load_shaders::texture_load_r10g11b11_rgba16_cs)};
  code[kLoadShaderIndexR10G11B11ToRGBA16SNorm] = {
      load_shaders::texture_load_r10g11b11_rgba16_snorm_cs,
      sizeof(load_shaders::texture_load_r10g11b11_rgba16_snorm_cs)};
  code[kLoadShaderIndexR11G11B10ToRGBA16] = {
      load_shaders::texture_load_r11g11b10_rgba16_cs,
      sizeof(load_shaders::texture_load_r11g11b10_rgba16_cs)};
  code[kLoadShaderIndexR11G11B10ToRGBA16SNorm] = {
      load_shaders::texture_load_r11g11b10_rgba16_snorm_cs,
      sizeof(load_shaders::texture_load_r11g11b10_rgba16_snorm_cs)};
  code[kLoadShaderIndexR16UNormToFloat] = {load_shaders::texture_load_r16_unorm_float_cs,
                                           sizeof(load_shaders::texture_load_r16_unorm_float_cs)};
  code[kLoadShaderIndexR16SNormToFloat] = {load_shaders::texture_load_r16_snorm_float_cs,
                                           sizeof(load_shaders::texture_load_r16_snorm_float_cs)};
  code[kLoadShaderIndexRG16UNormToFloat] = {load_shaders::texture_load_rg16_unorm_float_cs,
                                            sizeof(load_shaders::texture_load_rg16_unorm_float_cs)};
  code[kLoadShaderIndexRG16SNormToFloat] = {load_shaders::texture_load_rg16_snorm_float_cs,
                                            sizeof(load_shaders::texture_load_rg16_snorm_float_cs)};
  code[kLoadShaderIndexRGBA16UNormToFloat] = {
      load_shaders::texture_load_rgba16_unorm_float_cs,
      sizeof(load_shaders::texture_load_rgba16_unorm_float_cs)};
  code[kLoadShaderIndexRGBA16SNormToFloat] = {
      load_shaders::texture_load_rgba16_snorm_float_cs,
      sizeof(load_shaders::texture_load_rgba16_snorm_float_cs)};
  code[kLoadShaderIndexDXT1ToRGBA8] = {load_shaders::texture_load_dxt1_rgba8_cs,
                                       sizeof(load_shaders::texture_load_dxt1_rgba8_cs)};
  code[kLoadShaderIndexDXT3ToRGBA8] = {load_shaders::texture_load_dxt3_rgba8_cs,
                                       sizeof(load_shaders::texture_load_dxt3_rgba8_cs)};
  code[kLoadShaderIndexDXT5ToRGBA8] = {load_shaders::texture_load_dxt5_rgba8_cs,
                                       sizeof(load_shaders::texture_load_dxt5_rgba8_cs)};
  code[kLoadShaderIndexDXNToRG8] = {load_shaders::texture_load_dxn_rg8_cs,
                                    sizeof(load_shaders::texture_load_dxn_rg8_cs)};
  code[kLoadShaderIndexDXT3A] = {load_shaders::texture_load_dxt3a_cs,
                                 sizeof(load_shaders::texture_load_dxt3a_cs)};
  code[kLoadShaderIndexDXT3AAs1111ToARGB4] = {
      load_shaders::texture_load_dxt3aas1111_argb4_cs,
      sizeof(load_shaders::texture_load_dxt3aas1111_argb4_cs)};
  code[kLoadShaderIndexDXT5AToR8] = {load_shaders::texture_load_dxt5a_r8_cs,
                                     sizeof(load_shaders::texture_load_dxt5a_r8_cs)};
  code[kLoadShaderIndexCTX1] = {load_shaders::texture_load_ctx1_cs,
                                sizeof(load_shaders::texture_load_ctx1_cs)};
  code[kLoadShaderIndexDepthUnorm] = {load_shaders::texture_load_depth_unorm_cs,
                                      sizeof(load_shaders::texture_load_depth_unorm_cs)};
  code[kLoadShaderIndexDepthFloat] = {load_shaders::texture_load_depth_float_cs,
                                      sizeof(load_shaders::texture_load_depth_float_cs)};

  for (size_t i = 0; i < kLoadShaderCount; ++i) {
    if (!needed[i] || !code[i].first) {
      continue;
    }
    load_pipelines_[i] = rex::ui::vulkan::util::CreateComputePipeline(
        vulkan_device_, load_pipeline_layout_, code[i].first, code[i].second);
    if (load_pipelines_[i] == VK_NULL_HANDLE) {
      REXLOG_ERROR("TextureManager: Failed to create load compute pipeline {}", i);
      return false;
    }
  }

  return true;
}

void TextureManager::DestroyEntryResources(TextureEntry& entry) {
  if (vulkan_device_) {
    const auto& dfn = vulkan_device_->functions();
    const VkDevice device = vulkan_device_->device();
    for (const auto& [vk, view] : entry.views) {
      if (view != VK_NULL_HANDLE) {
        dfn.vkDestroyImageView(device, view, nullptr);
      }
    }
  }
  entry.views.clear();
  if (vma_allocator_ != VK_NULL_HANDLE && entry.image != VK_NULL_HANDLE) {
    vmaDestroyImage(vma_allocator_, entry.image, entry.allocation);
  }
  entry.image = VK_NULL_HANDLE;
  entry.allocation = VK_NULL_HANDLE;
}

void TextureManager::LogPerfStats() {
  ++stat_frames_;
  const uint64_t now_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
  if (stat_last_log_ns_ == 0) {
    stat_last_log_ns_ = now_ns;
    return;
  }
  if (now_ns - stat_last_log_ns_ < 1000000000ull) {
    return;
  }
  const uint64_t cb_total = watcher_ ? watcher_->stat_callbacks() : 0u;
  const uint64_t cb_pages_total = watcher_ ? watcher_->stat_callback_pages() : 0u;
  const uint64_t scans_total = watcher_ ? watcher_->stat_scans() : 0u;
  REXLOG_INFO(
      "TexStats: frames={} entries={} hash_calls={} hash_MiB={:.1f} hash_ms={:.2f} "
      "dirty_uploads={} identical_skips={} arms={} scans={} cb_calls={} cb_pages={} uploads={} "
      "upload_ms={:.2f}",
      stat_frames_, textures_.size(), stat_hash_calls_, double(stat_hash_bytes_) / 1048576.0,
      double(stat_hash_ns_) / 1e6, stat_dirty_uploads_, stat_identical_skips_, stat_arm_calls_,
      scans_total - prev_watcher_scans_, cb_total - prev_watcher_callbacks_,
      cb_pages_total - prev_watcher_callback_pages_, stat_uploads_,
      double(stat_upload_ns_) / 1e6);
  prev_watcher_callbacks_ = cb_total;
  prev_watcher_callback_pages_ = cb_pages_total;
  prev_watcher_scans_ = scans_total;
  stat_hash_calls_ = stat_hash_bytes_ = stat_hash_ns_ = stat_dirty_uploads_ =
      stat_identical_skips_ = stat_arm_calls_ = stat_frames_ = stat_uploads_ =
          stat_upload_ns_ = 0;
  stat_last_log_ns_ = now_ns;
  stat_dirty_log_budget_ = 4;
}

void TextureManager::SetMemory(rex::memory::Memory* memory, PhysicalWriteWatcher* watcher) {
  memory_ = memory;
  watcher_ = watcher;
  use_texture_watch_ =
      watcher_ != nullptr && watcher_->is_attached() && REXCVAR_GET(ssx_native_texture_watch);
}

void TextureManager::ArmEntry(TextureEntry& entry) {
  if (!use_texture_watch_ || !watcher_ || !watcher_->is_attached()) {
    entry.watched = false;
    return;
  }
  // Snapshot the epoch before arming and before the data is read: a write after this point
  // either faults (and bumps the epoch) or is already visible to the upcoming upload.
  entry.watch_epoch = watcher_->current_epoch();
  entry.checked_epoch = entry.watch_epoch;
  watcher_->ArmPageRange(entry.key.base_page, entry.guest_layout.base.level_data_extent_bytes);
  watcher_->ArmPageRange(entry.key.mip_page, entry.guest_layout.mips_total_extent_bytes);
  entry.watched = true;
  ++stat_arm_calls_;
}

bool TextureManager::IsEntryDirty(TextureEntry& entry) {
  if (!entry.watched || !watcher_ || !watcher_->is_attached()) {
    return true;
  }
  return watcher_->IsPageRangesDirty(
      entry.key.base_page, entry.guest_layout.base.level_data_extent_bytes,
      entry.key.mip_page, entry.guest_layout.mips_total_extent_bytes,
      entry.watch_epoch, entry.checked_epoch, &last_dirty_first_page_,
      &last_dirty_last_page_, &last_dirty_page_count_, &last_dirty_is_mips_);
}

void TextureManager::BeginFrame() {
  ++current_frame_;
  if (REXCVAR_GET(ssx_native_texture_stats)) {
    LogPerfStats();
  }
  if (submission_tracker_) {
    Reclaim(submission_tracker_->UpdateAndGetCompletedSubmission());
  }
}

void TextureManager::Reclaim(uint64_t completed_submission_index) {
  if (upload_buffer_pool_) {
    upload_buffer_pool_->Reclaim(completed_submission_index);
  }
  if (load_desc_pool_) {
    while (!pending_desc_frees_.empty() &&
           pending_desc_frees_.front().submission_index <= completed_submission_index) {
      load_desc_pool_->Free(pending_desc_frees_.front().pool_index);
      pending_desc_frees_.pop_front();
    }
  }
  if (vulkan_device_) {
    const auto& dfn = vulkan_device_->functions();
    const VkDevice device = vulkan_device_->device();
    while (!deferred_destroy_buffers_.empty() &&
           deferred_destroy_buffers_.front().submission_index <= completed_submission_index) {
      DeferredDestroyBuffer& b = deferred_destroy_buffers_.front();
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, b.buffer);
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, b.memory);
      deferred_destroy_buffers_.pop_front();
    }
    while (!deferred_destroy_images_.empty() &&
           deferred_destroy_images_.front().submission_index <= completed_submission_index) {
      DeferredDestroyImage& img = deferred_destroy_images_.front();
      for (VkImageView view : img.views) {
        if (view != VK_NULL_HANDLE) {
          dfn.vkDestroyImageView(device, view, nullptr);
        }
      }
      if (vma_allocator_ != VK_NULL_HANDLE && img.image != VK_NULL_HANDLE) {
        vmaDestroyImage(vma_allocator_, img.image, img.allocation);
      }
      deferred_destroy_images_.pop_front();
    }
  }
}

xenos::xe_gpu_texture_fetch_t TextureManager::ReadFetchConstantFromDevice(uint8_t* base,
                                                                           uint32_t dev,
                                                                           uint32_t slot) noexcept {
  xenos::xe_gpu_texture_fetch_t fetch{};
  if (!base || !IsPlausibleGuestAddr(dev) || slot >= kGuestTextureSlotCount) {
    return fetch;
  }
  const uint32_t addr = dev + 1152u + slot * 24u;
  fetch.dword_0 = LoadGuestU32(base, addr + 0u);
  fetch.dword_1 = LoadGuestU32(base, addr + 4u);
  fetch.dword_2 = LoadGuestU32(base, addr + 8u);
  fetch.dword_3 = LoadGuestU32(base, addr + 12u);
  fetch.dword_4 = LoadGuestU32(base, addr + 16u);
  fetch.dword_5 = LoadGuestU32(base, addr + 20u);
  return fetch;
}

xenos::xe_gpu_texture_fetch_t TextureManager::ReadFetchConstantFromD3DTexture(
    uint8_t* base, uint32_t tex_addr) noexcept {
  xenos::xe_gpu_texture_fetch_t fetch{};
  if (!base || !IsPlausibleGuestAddr(tex_addr)) {
    return fetch;
  }
  fetch.dword_0 = LoadGuestU32(base, tex_addr + 28u);
  fetch.dword_1 = LoadGuestU32(base, tex_addr + 32u);
  fetch.dword_2 = LoadGuestU32(base, tex_addr + 36u);
  fetch.dword_3 = LoadGuestU32(base, tex_addr + 40u);
  fetch.dword_4 = LoadGuestU32(base, tex_addr + 44u);
  fetch.dword_5 = LoadGuestU32(base, tex_addr + 48u);

  // D3DTexture headers store virtual/high-tagged addresses before SetTexture
  // (sub_823289B8) translates 0xE0000000+ physical pages with the +4 KiB offset.
  auto normalize_page = [](uint32_t addr20) noexcept -> uint32_t {
    if ((addr20 >> 17) == 7u) {
      return (addr20 + 1u) & 0x1FFFFu;
    }
    return addr20 & 0x1FFFFu;
  };
  fetch.base_address = normalize_page(fetch.base_address);
  fetch.mip_address = normalize_page(fetch.mip_address);
  return fetch;
}

bool TextureManager::BuildTextureKey(const xenos::xe_gpu_texture_fetch_t& fetch,
                                     TextureKey& key_out,
                                     uint8_t& swizzled_signs_out,
                                     FetchRejectReason* reject_reason_out,
                                     uint8_t* mip_min_level_out) const {
  key_out.MakeInvalid();
  swizzled_signs_out = uint8_t(xenos::TextureSign::kUnsigned) * uint8_t(0b01010101u);
  if (reject_reason_out) {
    *reject_reason_out = FetchRejectReason::kNotTexture;
  }
  auto reject = [reject_reason_out](FetchRejectReason reason) {
    if (reject_reason_out) {
      *reject_reason_out = reason;
    }
    return false;
  };

  if (fetch.type != xenos::FetchConstantType::kTexture) {
    return reject(FetchRejectReason::kNotTexture);
  }

  // Validate fetch fields before calling GetSubresourcesFromFetchConstant /
  // GetGuestTextureLayout so SDK assert_* invariants are never tripped by
  // uninitialized/stale slots.
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
      if (fetch.stacked || fetch.tiled || fetch.packed_mips ||
          fetch.size_1d.width >= xenos::kTexture2DCubeMaxWidthHeight) {
        return reject(FetchRejectReason::kInvalid1D);
      }
      break;
    case xenos::DataDimension::k2DOrStacked:
      break;
    case xenos::DataDimension::k3D:
      if (fetch.stacked) {
        return reject(FetchRejectReason::kInvalid3D);
      }
      break;
    case xenos::DataDimension::kCube:
      if (fetch.stacked || fetch.size_2d.stack_depth != 5u) {
        return reject(FetchRejectReason::kInvalidCube);
      }
      break;
  }

  const xenos::TextureFormat base_format = GetBaseFormat(fetch.format);
  const FormatInfo* format_info = FormatInfo::Get(base_format);
  if (!format_info || format_info->bytes_per_block() == 0u) {
    return reject(FetchRejectReason::kUnknownFormat);
  }

  uint32_t width_minus_1 = 0;
  uint32_t height_minus_1 = 0;
  uint32_t depth_or_array_size_minus_1 = 0;
  uint32_t base_page = 0;
  uint32_t mip_page = 0;
  uint32_t mip_min_level = 0;
  uint32_t mip_max_level = 0;
  texture_util::GetSubresourcesFromFetchConstant(fetch, &width_minus_1, &height_minus_1,
                                                 &depth_or_array_size_minus_1, &base_page,
                                                 &mip_page, &mip_min_level, &mip_max_level);
  if (mip_min_level_out) {
    *mip_min_level_out = uint8_t(mip_min_level);
  }
  if (base_page == 0u && mip_page == 0u) {
    return reject(FetchRejectReason::kNoPages);
  }
  if (base_page != 0u && fetch.pitch == 0u) {
    return reject(FetchRejectReason::kZeroPitch);
  }

  const uint32_t width = width_minus_1 + 1u;
  const uint32_t height = height_minus_1 + 1u;
  const uint32_t depth_or_array = depth_or_array_size_minus_1 + 1u;
  const auto& props = vulkan_device_->properties();
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      if (width > props.maxImageDimension2D || height > props.maxImageDimension2D ||
          depth_or_array > props.maxImageArrayLayers) {
        return reject(FetchRejectReason::kExtentTooLarge);
      }
      break;
    case xenos::DataDimension::k3D:
      if (width > props.maxImageDimension3D || height > props.maxImageDimension3D ||
          depth_or_array > props.maxImageDimension3D) {
        return reject(FetchRejectReason::kExtentTooLarge);
      }
      break;
    case xenos::DataDimension::kCube:
      if (width > props.maxImageDimensionCube || height > props.maxImageDimensionCube ||
          depth_or_array != 6u) {
        return reject(FetchRejectReason::kExtentTooLarge);
      }
      break;
  }

  key_out.base_page = base_page;
  key_out.mip_page = mip_page;
  key_out.dimension = fetch.dimension;
  key_out.width_minus_1 = width_minus_1;
  key_out.height_minus_1 = height_minus_1;
  key_out.depth_or_array_size_minus_1 = depth_or_array_size_minus_1;
  key_out.pitch = fetch.pitch;
  key_out.mip_max_level = mip_max_level;
  key_out.tiled = fetch.tiled;
  key_out.packed_mips = fetch.packed_mips;
  key_out.format = base_format;
  key_out.endianness = fetch.endianness;
  key_out.signed_separate = 0;
  key_out.is_gpu_resident = 0;
  key_out.is_valid = 1;

  swizzled_signs_out = texture_util::SwizzleSigns(fetch);
  return true;
}

const char* TextureManager::FetchRejectReasonName(FetchRejectReason reason) noexcept {
  switch (reason) {
    case FetchRejectReason::kNotTexture:
      return "not_texture";
    case FetchRejectReason::kInvalid1D:
      return "invalid_1d";
    case FetchRejectReason::kInvalid3D:
      return "invalid_3d";
    case FetchRejectReason::kInvalidCube:
      return "invalid_cube";
    case FetchRejectReason::kUnknownFormat:
      return "unknown_format";
    case FetchRejectReason::kNoPages:
      return "no_pages";
    case FetchRejectReason::kZeroPitch:
      return "zero_pitch";
    case FetchRejectReason::kExtentTooLarge:
      return "extent_too_large";
    default:
      return "unknown";
  }
}

void TextureManager::RecordFetchRejectLocked(const xenos::xe_gpu_texture_fetch_t& fetch,
                                             FetchRejectReason reason,
                                             const FetchDiagContext* diag) {
  const size_t reason_index = size_t(reason);
  if (reason_index < fetch_reject_reasons_.size()) {
    ++fetch_reject_reasons_[reason_index];
  }
  if (!REXCVAR_GET(ssx_native_texture_fetch_diag)) {
    return;
  }
  std::array<uint32_t, 6> dwords;
  std::memcpy(dwords.data(), &fetch, sizeof(dwords));
  for (FetchDiagSample& sample : fetch_diag_samples_) {
    if (sample.dwords == dwords) {
      ++sample.count;
      return;
    }
  }
  if (fetch_diag_samples_.size() >= kMaxFetchDiagSamples) {
    ++fetch_diag_dropped_;
    return;
  }
  FetchDiagSample sample;
  sample.dwords = dwords;
  sample.count = 1;
  sample.reason = reason;
  sample.stage = diag ? diag->stage : 0xFFu;
  sample.slot = diag ? diag->slot : 0xFFu;
  sample.vs_hash = diag ? diag->vs_hash : 0;
  sample.ps_hash = diag ? diag->ps_hash : 0;
  sample.type = uint8_t(fetch.type);
  sample.dimension = uint8_t(fetch.dimension);
  sample.format = uint8_t(fetch.format);
  sample.endianness = uint8_t(fetch.endianness);
  sample.tiled = uint8_t(fetch.tiled);
  sample.packed_mips = uint8_t(fetch.packed_mips);
  sample.stacked = uint8_t(fetch.stacked);
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
      sample.width = fetch.size_1d.width + 1u;
      sample.height = 1u;
      sample.depth = 1u;
      break;
    case xenos::DataDimension::k3D:
      sample.width = fetch.size_3d.width + 1u;
      sample.height = fetch.size_3d.height + 1u;
      sample.depth = fetch.size_3d.depth + 1u;
      break;
    default:
      sample.width = fetch.size_2d.width + 1u;
      sample.height = fetch.size_2d.height + 1u;
      sample.depth = fetch.size_2d.stack_depth + 1u;
      break;
  }
  sample.pitch = fetch.pitch;
  sample.base_page = fetch.base_address & 0x1FFFFu;
  sample.mip_page = fetch.mip_address & 0x1FFFFu;
  sample.mip_min_level = fetch.mip_min_level;
  sample.mip_max_level = fetch.mip_max_level;
  const FormatInfo* fmt_info = FormatInfo::Get(fetch.format);
  REXLOG_INFO(
      "TexFetchDiag: reason={} type={} dim={} fmt={}({}) {}x{}x{} base_page={:#07X} "
      "mip_page={:#07X} pitch={} mip_levels={}..{} tiled={} packed_mips={} stacked={} "
      "endian={} stage={} slot={} vs={:016X} ps={:016X} dwords={:08X} {:08X} {:08X} "
      "{:08X} {:08X} {:08X}",
      FetchRejectReasonName(reason), uint32_t(fetch.type), uint32_t(fetch.dimension),
      uint32_t(fetch.format), fmt_info ? fmt_info->name : "unknown", sample.width, sample.height,
      sample.depth, sample.base_page, sample.mip_page, sample.pitch, sample.mip_min_level,
      sample.mip_max_level, uint32_t(fetch.tiled), uint32_t(fetch.packed_mips),
      uint32_t(fetch.stacked), uint32_t(fetch.endianness), uint32_t(sample.stage),
      uint32_t(sample.slot), sample.vs_hash, sample.ps_hash, fetch.dword_0, fetch.dword_1,
      fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5);
  fetch_diag_samples_.push_back(sample);
}

const rex::graphics::vulkan::TextureHostFormatPair& TextureManager::GetHostFormatPair(
    const TextureKey& key) const {
  using namespace rex::graphics::vulkan;
  const TextureHostFormatPair& pair = host_formats_[uint32_t(key.format)];
  if (!pair.format_unsigned.block_compressed && !pair.format_signed.block_compressed) {
    return pair;
  }
  const FormatInfo* fmt_info = FormatInfo::Get(key.format);
  if (!(key.GetWidth() & (fmt_info->block_width - 1u)) &&
      !(key.GetHeight() & (fmt_info->block_height - 1u))) {
    return pair;
  }
  switch (key.format) {
    case xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP:
      return kTextureHostFormatGBGRUnaligned;
    case xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP:
      return kTextureHostFormatBGRGUnaligned;
    case xenos::TextureFormat::k_DXT1:
    case xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return kTextureHostFormatDXT1Unaligned;
    case xenos::TextureFormat::k_DXT2_3:
    case xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return kTextureHostFormatDXT2_3Unaligned;
    case xenos::TextureFormat::k_DXT4_5:
    case xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return kTextureHostFormatDXT4_5Unaligned;
    case xenos::TextureFormat::k_DXN:
      return kTextureHostFormatDXNUnaligned;
    case xenos::TextureFormat::k_DXT5A:
      return kTextureHostFormatDXT5AUnaligned;
    default:
      return pair;
  }
}

bool TextureManager::IsSignedVersionSeparateForFormat(const TextureKey& key) const {
  const auto& pair = GetHostFormatPair(key);
  if (pair.format_unsigned.format == VK_FORMAT_UNDEFINED ||
      pair.format_signed.format == VK_FORMAT_UNDEFINED) {
    return false;
  }
  return !pair.unsigned_signed_compatible;
}

TextureManager::TextureEntry* TextureManager::FindOrCreateEntry(const TextureKey& key,
                                                                 RtScale desired_scale,
                                                                 bool exact_scale) {
  desired_scale.x = std::max(desired_scale.x, 1u);
  desired_scale.y = std::max(desired_scale.y, 1u);
  auto it = textures_.find(key);
  const bool recreating = (it != textures_.end()) && exact_scale &&
                          (it->second.scale_x != desired_scale.x ||
                           it->second.scale_y != desired_scale.y);
  if (it != textures_.end() && !recreating) {
    return &it->second;
  }

  const auto& host_pair = GetHostFormatPair(key);
  VkFormat formats[2] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
  if (host_pair.format_signed.format == VK_FORMAT_UNDEFINED) {
    formats[0] = host_pair.format_unsigned.format;
  } else if (host_pair.format_unsigned.format == VK_FORMAT_UNDEFINED) {
    formats[0] = host_pair.format_signed.format;
  } else if (IsSignedVersionSeparateForFormat(key)) {
    formats[0] = key.signed_separate ? host_pair.format_signed.format
                                     : host_pair.format_unsigned.format;
  } else {
    formats[0] = host_pair.format_unsigned.format;
    if (host_pair.format_signed.format != host_pair.format_unsigned.format) {
      formats[1] = host_pair.format_signed.format;
    }
  }
  if (formats[0] == VK_FORMAT_UNDEFINED) {
    return nullptr;
  }

  const texture_util::TextureGuestLayout guest_layout =
      recreating ? it->second.guest_layout : key.GetGuestLayout();
  const uint32_t base_bytes = guest_layout.base.level_data_extent_bytes;
  const uint32_t mips_bytes = guest_layout.mips_total_extent_bytes;
  if (!recreating) {
    if (!extent_warning_logged_) {
      const FormatInfo* guest_format_info = FormatInfo::Get(key.format);
      const uint64_t expected_base_bytes =
          guest_format_info ? EstimateGuestBaseUpperBoundBytes(key, *guest_format_info) : 0u;
      // A mip chain can't address more than the base level, but packed mips and tiled padding
      // make the bound fuzzy - allow several times the base bound before warning.
      const uint64_t expected_mips_bytes = expected_base_bytes * std::max(key.mip_max_level, 1u);
      const uint64_t extent_limit = expected_base_bytes * 4u + (UINT64_C(1) << 20);
      const uint64_t mips_limit = expected_mips_bytes * 4u + (UINT64_C(1) << 20);
      if (expected_base_bytes != 0u && (base_bytes > extent_limit || mips_bytes > mips_limit)) {
        extent_warning_logged_ = true;
        REXLOG_WARN(
            "TextureManager: guest extent looks implausible for {}x{}x{} {} fmt={} tiled={} "
            "pitch={} base_page={:#x}: base_bytes={} (fit <= {}), mips_bytes={} (fit <= {}); "
            "check the fetch constant layout/depth decode",
            key.GetWidth(), key.GetHeight(), key.GetDepthOrArraySize(),
            DimensionShortName(key.dimension, key.GetDepthOrArraySize()),
            guest_format_info ? guest_format_info->name : "unknown", uint32_t(key.tiled),
            key.pitch << 5, uint32_t(key.base_page), base_bytes, extent_limit, mips_bytes,
            mips_limit);
      }
    }
    if (base_bytes > 0u) {
      const uint64_t base_start = uint64_t(key.base_page) << 12;
      if (base_start + rex::align(uint64_t(base_bytes), uint64_t(16)) > 0x20000000ull) {
        return nullptr;
      }
    }
    if (mips_bytes > 0u) {
      const uint64_t mips_start = uint64_t(key.mip_page) << 12;
      if (mips_start + rex::align(uint64_t(mips_bytes), uint64_t(16)) > 0x20000000ull) {
        return nullptr;
      }
    }
  }

  const bool is_3d = key.dimension == xenos::DataDimension::k3D;
  const uint32_t depth_or_layers = key.GetDepthOrArraySize();
  const uint32_t host_w = key.GetWidth() * desired_scale.x;
  const uint32_t host_h = key.GetHeight() * desired_scale.y;

  VkFormatProperties fmt_props{};
  vulkan_device_->vulkan_instance()->functions().vkGetPhysicalDeviceFormatProperties(
      vulkan_device_->physical_device(), formats[0], &fmt_props);
  const bool supports_transfer_src =
      (fmt_props.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) != 0;

  VkImageCreateInfo image_info{};
  image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  if (formats[1] != VK_FORMAT_UNDEFINED) {
    image_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
  }
  if (key.dimension == xenos::DataDimension::kCube) {
    image_info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
  }
  image_info.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
  image_info.format = formats[0];
  image_info.extent.width = host_w;
  image_info.extent.height = host_h;
  image_info.extent.depth = is_3d ? depth_or_layers : 1u;
  image_info.mipLevels = key.mip_max_level + 1u;
  image_info.arrayLayers = is_3d ? 1u : depth_or_layers;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  if (readback_enabled_ && supports_transfer_src) {
    image_info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  }
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  VkImageFormatListCreateInfo format_list_info{};
  if (formats[1] != VK_FORMAT_UNDEFINED &&
      vulkan_device_->extensions().ext_1_2_KHR_image_format_list) {
    format_list_info.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    format_list_info.viewFormatCount = 2;
    format_list_info.pViewFormats = formats;
    image_info.pNext = &format_list_info;
  }

  VmaAllocationCreateInfo alloc_info{};
  alloc_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

  VkImage image = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  if (vmaCreateImage(vma_allocator_, &image_info, &alloc_info, &image, &allocation, nullptr) !=
      VK_SUCCESS) {
    REXLOG_ERROR("TextureManager: vmaCreateImage failed ({}x{} fmt={})", host_w, host_h,
                 FormatInfo::Get(key.format)->name);
    return nullptr;
  }

  if (recreating) {
    TextureEntry& entry = it->second;
    DeferredDestroyImage old_img{};
    old_img.image = entry.image;
    old_img.allocation = entry.allocation;
    old_img.views.reserve(entry.views.size());
    for (const auto& [vk, view] : entry.views) {
      if (view != VK_NULL_HANDLE) {
        old_img.views.push_back(view);
      }
    }
    old_img.submission_index =
        submission_tracker_
            ? std::max(entry.last_usage_submission, submission_tracker_->GetCurrentSubmission())
            : 0u;
    if (old_img.image != VK_NULL_HANDLE || !old_img.views.empty()) {
      deferred_destroy_images_.push_back(std::move(old_img));
    }
    entry.views.clear();
    entry.image = image;
    entry.allocation = allocation;
    entry.host_width = host_w;
    entry.host_height = host_h;
    entry.scale_x = uint8_t(desired_scale.x);
    entry.scale_y = uint8_t(desired_scale.y);
    entry.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    entry.uploaded = false;
    entry.invalidated = true;
    fast_resolve_.fill({});
    return &entry;
  }

  auto [inserted_it, inserted] = textures_.emplace(key, TextureEntry{});
  TextureEntry& entry = inserted_it->second;
  entry.key = key;
  entry.guest_layout = guest_layout;
  entry.image = image;
  entry.allocation = allocation;
  entry.image_format = formats[0];
  entry.format_unsigned = host_pair.format_unsigned.format;
  entry.format_signed = host_pair.format_signed.format;
  entry.supports_transfer_src = supports_transfer_src;
  entry.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
  entry.uploaded = false;
  entry.invalidated = true;
  entry.host_width = host_w;
  entry.host_height = host_h;
  entry.scale_x = uint8_t(desired_scale.x);
  entry.scale_y = uint8_t(desired_scale.y);

  if (REXCVAR_GET(ssx_native_texture_stats)) {
    REXLOG_INFO(
        "TexStats: new {}x{}x{} {} fmt={} tiled={} packed_mips={} pitch={} "
        "base_page={:#x} base_bytes={} mips_bytes={}",
        key.GetWidth(), key.GetHeight(), key.GetDepthOrArraySize(),
        DimensionShortName(key.dimension, key.GetDepthOrArraySize()),
        FormatInfo::Get(key.format)->name, uint32_t(key.tiled), uint32_t(key.packed_mips),
        key.pitch << 5, uint32_t(key.base_page), base_bytes, mips_bytes);
  }

  ++distinct_by_format_[uint32_t(key.format) & 0x3Fu];
  return &entry;
}

VkImageView TextureManager::GetOrCreateView(TextureEntry& entry, bool is_signed,
                                            uint32_t host_swizzle, bool is_array) {
  const xenos::DataDimension dim = entry.key.dimension;
  if (dim == xenos::DataDimension::k3D || dim == xenos::DataDimension::kCube) {
    is_array = false;
  }

  const auto& pair = GetHostFormatPair(entry.key);
  const VkFormat view_format =
      (is_signed ? pair.format_signed : pair.format_unsigned).format;
  if (view_format == VK_FORMAT_UNDEFINED) {
    return VK_NULL_HANDLE;
  }

  if (!vulkan_device_->properties().imageViewFormatSwizzle) {
    host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  }

  TextureViewKey vkey{};
  vkey.is_signed_separate_view =
      (is_signed && pair.format_signed.format != pair.format_unsigned.format) ? 1u : 0u;
  vkey.host_swizzle = host_swizzle;
  vkey.is_array = is_array ? 1u : 0u;

  if (auto it = entry.views.find(vkey.value); it != entry.views.end()) {
    return it->second;
  }

  VkImageViewCreateInfo view_info{};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = entry.image;
  view_info.format = view_format;
  view_info.components.r = ToVkComponentSwizzle(host_swizzle, 0);
  view_info.components.g = ToVkComponentSwizzle(host_swizzle, 1);
  view_info.components.b = ToVkComponentSwizzle(host_swizzle, 2);
  view_info.components.a = ToVkComponentSwizzle(host_swizzle, 3);
  view_info.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  switch (dim) {
    case xenos::DataDimension::k3D:
      view_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
      break;
    case xenos::DataDimension::kCube:
      view_info.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
      break;
    default:
      if (is_array) {
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      } else {
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.subresourceRange.layerCount = 1;
      }
      break;
  }

  VkImageView view = VK_NULL_HANDLE;
  if (vulkan_device_->functions().vkCreateImageView(vulkan_device_->device(), &view_info, nullptr,
                                                    &view) != VK_SUCCESS) {
    REXLOG_ERROR("TextureManager: vkCreateImageView failed (vk_fmt={})", uint32_t(view_format));
    return VK_NULL_HANDLE;
  }
  entry.views.emplace(vkey.value, view);
  return view;
}

uint64_t TextureManager::ComputeContentFingerprint(const TextureEntry& entry) const {
  if (!memory_) {
    return 0;
  }
  uint64_t h = 14695981039346656037ull;
  ++stat_hash_calls_;
  const bool tiled = entry.key.tiled != 0;
  const uint32_t base_phys = entry.key.base_page << 12;
  const uint32_t base_size =
      entry.key.base_page != 0u && base_phys < kPhysicalMemBytes
          ? std::min(entry.guest_layout.base.level_data_extent_bytes,
                     kPhysicalMemBytes - base_phys)
          : 0u;
  if (base_size > 0u) {
    const uint8_t* ptr = memory_->TranslatePhysical<const uint8_t*>(base_phys);
    if (ptr) {
      stat_hash_bytes_ += base_size;
      h ^= uint64_t(base_size) * 0x9E3779B97F4A7C15ull;
      h = HashExtent(ptr, base_size, tiled, 2u * 1024u * 1024u, h);
    }
  }
  const uint32_t mip_phys = entry.key.mip_page << 12;
  const uint32_t mips_size =
      entry.key.mip_page != 0u && mip_phys < kPhysicalMemBytes
          ? std::min(entry.guest_layout.mips_total_extent_bytes, kPhysicalMemBytes - mip_phys)
          : 0u;
  if (mips_size > 0u) {
    const uint8_t* mptr = memory_->TranslatePhysical<const uint8_t*>(mip_phys);
    if (mptr) {
      stat_hash_bytes_ += mips_size;
      h ^= uint64_t(mips_size) * 0xBF58476D1CE4E5B9ull;
      h = HashExtent(mptr, mips_size, tiled, 1u * 1024u * 1024u, h);
    }
  }
  return h;
}

bool TextureManager::EnsureScratchBuffer(VkDeviceSize required_bytes) {
  if (required_bytes <= scratch_buffer_size_ && scratch_buffer_ != VK_NULL_HANDLE) {
    return true;
  }
  if (scratch_buffer_ != VK_NULL_HANDLE) {
    // The command buffer being recorded may already reference the old scratch buffer through a
    // texture_load descriptor set, so it can only be destroyed once the current submission is done.
    deferred_destroy_buffers_.push_back(
        {scratch_buffer_, scratch_buffer_memory_, submission_tracker_->GetCurrentSubmission()});
    scratch_buffer_ = VK_NULL_HANDLE;
    scratch_buffer_memory_ = VK_NULL_HANDLE;
    scratch_buffer_size_ = 0;
  }
  const VkDeviceSize alloc_bytes =
      std::max<VkDeviceSize>(rex::align(required_bytes, VkDeviceSize(65536)), 1024u * 1024u);
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device_, alloc_bytes,
          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
              VK_BUFFER_USAGE_TRANSFER_DST_BIT,
          rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, scratch_buffer_,
          scratch_buffer_memory_)) {
    REXLOG_ERROR("TextureManager: Failed to allocate {} byte scratch buffer", alloc_bytes);
    return false;
  }
  scratch_buffer_size_ = alloc_bytes;
  return true;
}

bool TextureManager::EnsureReadbackBuffer(VkDeviceSize required_bytes) {
  if (required_bytes <= readback_buffer_size_ && readback_buffer_ != VK_NULL_HANDLE) {
    return true;
  }
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  if (readback_buffer_ != VK_NULL_HANDLE) {
    submission_tracker_->AwaitAllSubmissionsCompletion();
    if (readback_mapped_ && readback_buffer_memory_ != VK_NULL_HANDLE) {
      dfn.vkUnmapMemory(device, readback_buffer_memory_);
      readback_mapped_ = nullptr;
    }
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, readback_buffer_);
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, readback_buffer_memory_);
    readback_buffer_size_ = 0;
    readback_buffer_memory_type_ = UINT32_MAX;
  }
  const VkDeviceSize alloc_bytes =
      std::max<VkDeviceSize>(rex::align(required_bytes, VkDeviceSize(65536)), 1024u * 1024u);
  VkDeviceSize actual_mem_size = 0;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device_, alloc_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
          rex::ui::vulkan::util::MemoryPurpose::kReadback, readback_buffer_,
          readback_buffer_memory_, &readback_buffer_memory_type_, &actual_mem_size)) {
    REXLOG_ERROR("TextureManager: Failed to allocate {} byte readback buffer", alloc_bytes);
    return false;
  }
  if (dfn.vkMapMemory(device, readback_buffer_memory_, 0, VK_WHOLE_SIZE, 0, &readback_mapped_) !=
      VK_SUCCESS) {
    REXLOG_ERROR("TextureManager: Failed to map readback buffer");
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, readback_buffer_);
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, readback_buffer_memory_);
    readback_buffer_memory_type_ = UINT32_MAX;
    return false;
  }
  readback_buffer_size_ = alloc_bytes;
  return true;
}

bool TextureManager::AcquireSourceUploadBuffer(uint64_t submission_index, const void* src_bytes,
                                               size_t copy_bytes, size_t aligned_range_bytes,
                                               size_t offset_alignment, VkBuffer& buffer_out,
                                               VkDeviceSize& offset_out) {
  if (aligned_range_bytes <= kUploadPoolPageSize && upload_buffer_pool_) {
    uint8_t* mapping = upload_buffer_pool_->Request(submission_index, aligned_range_bytes,
                                                    offset_alignment, buffer_out, offset_out);
    if (!mapping) {
      return false;
    }
    if (copy_bytes > 0) {
      std::memcpy(mapping, src_bytes, copy_bytes);
    }
    if (aligned_range_bytes > copy_bytes) {
      std::memset(mapping + copy_bytes, 0, aligned_range_bytes - copy_bytes);
    }
    return true;
  }

  // Oversized texture (> 8 MiB, e.g. 128x128x256 3D snow trail): dedicated upload buffer.
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint32_t mem_type = UINT32_MAX;
  VkDeviceSize mem_size = 0;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device_, aligned_range_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
          rex::ui::vulkan::util::MemoryPurpose::kUpload, buf, mem, &mem_type, &mem_size)) {
    return false;
  }
  void* mapping = nullptr;
  if (dfn.vkMapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, &mapping) != VK_SUCCESS) {
    dfn.vkDestroyBuffer(device, buf, nullptr);
    dfn.vkFreeMemory(device, mem, nullptr);
    return false;
  }
  auto* dst = static_cast<uint8_t*>(mapping);
  if (copy_bytes > 0) {
    std::memcpy(dst, src_bytes, copy_bytes);
  }
  if (aligned_range_bytes > copy_bytes) {
    std::memset(dst + copy_bytes, 0, aligned_range_bytes - copy_bytes);
  }
  rex::ui::vulkan::util::FlushMappedMemoryRange(vulkan_device_, mem, mem_type, 0, mem_size,
                                                aligned_range_bytes);
  dfn.vkUnmapMemory(device, mem);

  deferred_destroy_buffers_.push_back({buf, mem, submission_index});
  buffer_out = buf;
  offset_out = 0;
  return true;
}

bool TextureManager::RecordUploadCommands(TextureEntry& entry, VkCommandBuffer cmd,
                                          uint64_t submission_index,
                                          std::vector<size_t>& allocated_desc_sets_out) {
  if (!memory_) {
    return false;
  }
  const TextureKey& key = entry.key;
  const auto& host_pair = GetHostFormatPair(key);
  bool host_is_signed = false;
  if (IsSignedVersionSeparateForFormat(key)) {
    host_is_signed = key.signed_separate != 0;
  } else {
    host_is_signed = host_pair.format_unsigned.load_shader == kLoadShaderIndexUnknown;
  }
  const auto& host_fmt = host_is_signed ? host_pair.format_signed : host_pair.format_unsigned;
  const LoadShaderIndex load_shader = host_fmt.load_shader;
  if (load_shader == kLoadShaderIndexUnknown || load_pipelines_[load_shader] == VK_NULL_HANDLE) {
    return false;
  }
  const VkPipeline pipeline = load_pipelines_[load_shader];
  const LoadShaderInfo& load_info = GetLoadShaderInfo(load_shader);

  LoadShaderIndex float_convert_shader = kLoadShaderIndexUnknown;
  if (host_fmt.format == VK_FORMAT_R16G16B16A16_SFLOAT) {
    switch (load_shader) {
      case kLoadShaderIndexR10G11B11ToRGBA16:
      case kLoadShaderIndexR11G11B10ToRGBA16:
        float_convert_shader = kLoadShaderIndexRGBA16UNormToFloat;
        break;
      case kLoadShaderIndexR10G11B11ToRGBA16SNorm:
      case kLoadShaderIndexR11G11B10ToRGBA16SNorm:
        float_convert_shader = kLoadShaderIndexRGBA16SNormToFloat;
        break;
      default:
        break;
    }
  }
  VkPipeline pipeline_float_convert = VK_NULL_HANDLE;
  const LoadShaderInfo* load_info_float_convert = nullptr;
  if (float_convert_shader != kLoadShaderIndexUnknown) {
    pipeline_float_convert = load_pipelines_[float_convert_shader];
    if (pipeline_float_convert == VK_NULL_HANDLE) {
      return false;
    }
    load_info_float_convert = &GetLoadShaderInfo(float_convert_shader);
  }

  const texture_util::TextureGuestLayout& guest_layout = entry.guest_layout;
  const bool load_base = key.base_page != 0u && guest_layout.base.level_data_extent_bytes != 0u;
  const bool load_mips = key.mip_page != 0u && key.mip_max_level != 0u &&
                         guest_layout.mips_total_extent_bytes != 0u;
  if (!load_base && !load_mips) {
    return false;
  }

  const bool is_3d = key.dimension == xenos::DataDimension::k3D;
  const uint32_t width = key.GetWidth();
  const uint32_t height = key.GetHeight();
  const uint32_t depth_or_array = key.GetDepthOrArraySize();
  const uint32_t depth = is_3d ? depth_or_array : 1u;
  const uint32_t array_size = is_3d ? 1u : depth_or_array;
  const FormatInfo* guest_fmt_info = FormatInfo::Get(key.format);
  const uint32_t block_w = guest_fmt_info->block_width;
  const uint32_t block_h = guest_fmt_info->block_height;
  const uint32_t bytes_per_block = guest_fmt_info->bytes_per_block();

  const uint32_t level_first = load_base ? 0u : 1u;
  const uint32_t level_last = load_mips ? key.mip_max_level : 0u;
  const uint32_t level_packed = guest_layout.packed_level;
  const uint32_t level_stored_first = std::min(level_first, level_packed);
  const uint32_t level_stored_last = std::min(level_last, level_packed);

  uint32_t loop_level_first = 0;
  uint32_t loop_level_last = 0;
  if (level_packed == 0u) {
    loop_level_first = uint32_t(level_first != 0u);
    loop_level_last = uint32_t(level_last != 0u);
  } else {
    loop_level_first = level_stored_first;
    loop_level_last = level_stored_last;
  }

  const uint32_t host_block_w = host_fmt.block_compressed ? block_w : 1u;
  const uint32_t host_block_h = host_fmt.block_compressed ? block_h : 1u;
  uint32_t host_x_blocks_per_thread = UINT32_C(1) << load_info.guest_x_blocks_per_thread_log2;
  if (!host_fmt.block_compressed) {
    host_x_blocks_per_thread *= block_w;
  }

  struct HostLayout {
    VkDeviceSize offset_bytes = 0;
    VkDeviceSize slice_size_bytes = 0;
    uint32_t x_pitch_blocks = 0;
    uint32_t y_pitch_blocks = 0;
  };
  HostLayout host_layout_base{};
  HostLayout host_layout_mips[xenos::kTextureMaxMips]{};
  VkDeviceSize host_buffer_size = 0;

  for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
    const bool is_base = (loop_level == 0u);
    const uint32_t level = (level_packed == 0u) ? 0u : loop_level;
    HostLayout& hl = is_base ? host_layout_base : host_layout_mips[level];
    hl.offset_bytes = host_buffer_size;
    uint32_t x_texels = 0;
    uint32_t y_texels = 0;
    uint32_t z_texels = 0;
    if (level == level_packed) {
      const auto& gl = is_base ? guest_layout.base : guest_layout.mips[level];
      x_texels = gl.x_extent_blocks * block_w;
      y_texels = gl.y_extent_blocks * block_h;
      z_texels = gl.z_extent;
    } else {
      x_texels = std::max(width >> level, UINT32_C(1));
      y_texels = std::max(height >> level, UINT32_C(1));
      z_texels = std::max(depth >> level, UINT32_C(1));
    }
    hl.x_pitch_blocks =
        rex::round_up((x_texels + host_block_w - 1u) / host_block_w, host_x_blocks_per_thread);
    hl.y_pitch_blocks = (y_texels + host_block_h - 1u) / host_block_h;
    hl.slice_size_bytes = VkDeviceSize(load_info.bytes_per_host_block) * hl.x_pitch_blocks *
                          hl.y_pitch_blocks * z_texels;
    host_buffer_size += hl.slice_size_bytes * array_size;
  }

  if (host_buffer_size == 0 || !EnsureScratchBuffer(host_buffer_size)) {
    return false;
  }

  const size_t ssbo_align = std::max<size_t>(
      size_t(16),
      size_t(rex::next_pow2(
          std::max<VkDeviceSize>(vulkan_device_->properties().minStorageBufferOffsetAlignment,
                                 1u))));
  const size_t source_len_align = size_t(1) << load_info.source_bpe_log2;

  VkBuffer base_src_buf = VK_NULL_HANDLE;
  VkDeviceSize base_src_off = 0;
  VkDeviceSize base_src_range = 0;
  if (level_first == 0u) {
    const uint32_t base_bytes = guest_layout.base.level_data_extent_bytes;
    base_src_range = rex::align(size_t(base_bytes), source_len_align);
    const uint8_t* guest_ptr = memory_->TranslatePhysical<const uint8_t*>(key.base_page << 12);
    if (!guest_ptr || !AcquireSourceUploadBuffer(submission_index, guest_ptr, base_bytes,
                                                 size_t(base_src_range), ssbo_align, base_src_buf,
                                                 base_src_off)) {
      return false;
    }
  }

  VkBuffer mips_src_buf = VK_NULL_HANDLE;
  VkDeviceSize mips_src_off = 0;
  VkDeviceSize mips_src_range = 0;
  if (level_last != 0u) {
    const uint32_t mips_bytes = guest_layout.mips_total_extent_bytes;
    mips_src_range = rex::align(size_t(mips_bytes), source_len_align);
    const uint8_t* guest_ptr = memory_->TranslatePhysical<const uint8_t*>(key.mip_page << 12);
    if (!guest_ptr || !AcquireSourceUploadBuffer(submission_index, guest_ptr, mips_bytes,
                                                 size_t(mips_src_range), ssbo_align, mips_src_buf,
                                                 mips_src_off)) {
      return false;
    }
  }

  const size_t dest_desc_idx = load_desc_pool_->Allocate();
  if (dest_desc_idx == SIZE_MAX) {
    return false;
  }
  allocated_desc_sets_out.push_back(dest_desc_idx);
  const VkDescriptorSet dest_desc = load_desc_pool_->Get(dest_desc_idx);

  VkDescriptorSet src_base_desc = VK_NULL_HANDLE;
  VkDescriptorSet src_mips_desc = VK_NULL_HANDLE;
  if (level_first == 0u) {
    const size_t idx = load_desc_pool_->Allocate();
    if (idx == SIZE_MAX) {
      return false;
    }
    allocated_desc_sets_out.push_back(idx);
    src_base_desc = load_desc_pool_->Get(idx);
  }
  if (level_last != 0u) {
    const size_t idx = load_desc_pool_->Allocate();
    if (idx == SIZE_MAX) {
      return false;
    }
    allocated_desc_sets_out.push_back(idx);
    src_mips_desc = load_desc_pool_->Get(idx);
  }

  std::array<VkWriteDescriptorSet, 3> writes{};
  uint32_t write_count = 0;
  VkDescriptorBufferInfo dest_info{scratch_buffer_, 0, host_buffer_size};
  {
    auto& w = writes[write_count++];
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = dest_desc;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &dest_info;
  }
  VkDescriptorBufferInfo base_info{base_src_buf, base_src_off, base_src_range};
  if (src_base_desc != VK_NULL_HANDLE) {
    auto& w = writes[write_count++];
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = src_base_desc;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &base_info;
  }
  VkDescriptorBufferInfo mips_info{mips_src_buf, mips_src_off, mips_src_range};
  if (src_mips_desc != VK_NULL_HANDLE) {
    auto& w = writes[write_count++];
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = src_mips_desc;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &mips_info;
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  dfn.vkUpdateDescriptorSets(device, write_count, writes.data(), 0, nullptr);

  // Ensure any previous transfer/compute use of scratch_buffer_ completes before overwriting.
  VkBufferMemoryBarrier scratch_acquire{};
  scratch_acquire.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  scratch_acquire.srcAccessMask =
      VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  scratch_acquire.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  scratch_acquire.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  scratch_acquire.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  scratch_acquire.buffer = scratch_buffer_;
  scratch_acquire.offset = 0;
  scratch_acquire.size = host_buffer_size;
  // Untiling compute + copy to the texture image. The destructor writes the
  // second timestamp after the transition to SHADER_READ_ONLY; no render pass
  // is active in the renderer's command buffer here (only `cmd` matches the
  // current submission slot when the upload was requested from a draw).
  GpuTimerScope gpu_scope(cmd, GpuCategory::kTextureLoad, "texload");
  dfn.vkCmdPipelineBarrier(
      cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &scratch_acquire, 0, nullptr);

  dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_, 0, 1,
                              &dest_desc, 0, nullptr);

  LoadConstants lc{};
  lc.is_tiled_3d_endian_scale = uint32_t(key.tiled) | (uint32_t(is_3d) << 1) |
                                (uint32_t(key.endianness) << 2) | (UINT32_C(1) << 4) |
                                (UINT32_C(1) << 7);

  VkDescriptorSet current_src_desc = VK_NULL_HANDLE;
  const uint32_t guest_x_blocks_per_group_log2 = load_info.GetGuestXBlocksPerGroupLog2();

  for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
    const bool is_base = (loop_level == 0u);
    const uint32_t level = (level_packed == 0u) ? 0u : loop_level;

    const VkDescriptorSet src_desc = is_base ? src_base_desc : src_mips_desc;
    if (current_src_desc != src_desc) {
      current_src_desc = src_desc;
      dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_, 1, 1,
                                  &src_desc, 0, nullptr);
    }

    lc.guest_offset = is_base ? 0u : guest_layout.mip_offsets_bytes[level];
    const auto& level_gl = is_base ? guest_layout.base : guest_layout.mips[level];
    uint32_t level_guest_pitch = level_gl.row_pitch_bytes;
    if (key.tiled) {
      level_guest_pitch /= bytes_per_block;
    }
    lc.guest_pitch_aligned = level_guest_pitch;
    lc.guest_z_stride_block_rows_aligned = level_gl.z_slice_stride_block_rows;

    uint32_t level_w = 0;
    uint32_t level_h = 0;
    uint32_t level_d = 0;
    if (level == level_packed) {
      level_w = level_gl.x_extent_blocks * block_w;
      level_h = level_gl.y_extent_blocks * block_h;
      level_d = level_gl.z_extent;
    } else {
      level_w = std::max(width >> level, UINT32_C(1));
      level_h = std::max(height >> level, UINT32_C(1));
      level_d = std::max(depth >> level, UINT32_C(1));
    }
    lc.size_blocks[0] = (level_w + block_w - 1u) / block_w;
    lc.size_blocks[1] = (level_h + block_h - 1u) / block_h;
    lc.size_blocks[2] = level_d;
    lc.height_texels = level_h;

    const uint32_t group_x =
        (lc.size_blocks[0] + ((UINT32_C(1) << guest_x_blocks_per_group_log2) - 1u)) >>
        guest_x_blocks_per_group_log2;
    const uint32_t group_y =
        (lc.size_blocks[1] + ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1u)) >>
        kLoadGuestYBlocksPerGroupLog2;

    const HostLayout& hl = is_base ? host_layout_base : host_layout_mips[level];
    lc.host_offset = uint32_t(hl.offset_bytes);
    lc.host_pitch = load_info.bytes_per_host_block * hl.x_pitch_blocks;

    dfn.vkCmdPushConstants(cmd, load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(lc),
                           &lc);
    for (uint32_t slice = 0; slice < array_size; ++slice) {
      if (slice != 0u) {
        dfn.vkCmdPushConstants(cmd, load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                               offsetof(LoadConstants, guest_offset), sizeof(lc.guest_offset),
                               &lc.guest_offset);
        dfn.vkCmdPushConstants(cmd, load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                               offsetof(LoadConstants, host_offset), sizeof(lc.host_offset),
                               &lc.host_offset);
      }
      dfn.vkCmdDispatch(cmd, group_x, group_y, lc.size_blocks[2]);
      lc.guest_offset += level_gl.array_slice_stride_bytes;
      lc.host_offset += uint32_t(hl.slice_size_bytes);
    }
  }

  if (pipeline_float_convert != VK_NULL_HANDLE && load_info_float_convert) {
    VkBufferMemoryBarrier convert_barrier{};
    convert_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    convert_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    convert_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    convert_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    convert_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    convert_barrier.buffer = scratch_buffer_;
    convert_barrier.offset = 0;
    convert_barrier.size = host_buffer_size;
    dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1,
                             &convert_barrier, 0, nullptr);

    dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_float_convert);
    dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_, 0, 1,
                                &dest_desc, 0, nullptr);
    dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_, 1, 1,
                                &dest_desc, 0, nullptr);

    LoadConstants fc{};
    fc.is_tiled_3d_endian_scale =
        (uint32_t(is_3d) << 1) | (UINT32_C(1) << 4) | (UINT32_C(1) << 7);
    const uint32_t fc_group_x_log2 = load_info_float_convert->GetGuestXBlocksPerGroupLog2();

    for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
      const bool is_base = (loop_level == 0u);
      const uint32_t level = (level_packed == 0u) ? 0u : loop_level;
      const auto& level_gl = is_base ? guest_layout.base : guest_layout.mips[level];

      uint32_t level_w = 0;
      uint32_t level_h = 0;
      uint32_t level_d = 0;
      if (level == level_packed) {
        level_w = level_gl.x_extent_blocks * block_w;
        level_h = level_gl.y_extent_blocks * block_h;
        level_d = level_gl.z_extent;
      } else {
        level_w = std::max(width >> level, UINT32_C(1));
        level_h = std::max(height >> level, UINT32_C(1));
        level_d = std::max(depth >> level, UINT32_C(1));
      }
      fc.size_blocks[0] = (level_w + block_w - 1u) / block_w;
      fc.size_blocks[1] = (level_h + block_h - 1u) / block_h;
      fc.size_blocks[2] = level_d;
      fc.height_texels = level_h;

      const uint32_t group_x = (fc.size_blocks[0] + ((UINT32_C(1) << fc_group_x_log2) - 1u)) >>
                               fc_group_x_log2;
      const uint32_t group_y =
          (fc.size_blocks[1] + ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1u)) >>
          kLoadGuestYBlocksPerGroupLog2;

      const HostLayout& hl = is_base ? host_layout_base : host_layout_mips[level];
      fc.guest_offset = uint32_t(hl.offset_bytes);
      fc.guest_pitch_aligned = load_info_float_convert->bytes_per_host_block * hl.x_pitch_blocks;
      fc.guest_z_stride_block_rows_aligned = hl.y_pitch_blocks;
      fc.host_offset = uint32_t(hl.offset_bytes);
      fc.host_pitch = load_info_float_convert->bytes_per_host_block * hl.x_pitch_blocks;

      dfn.vkCmdPushConstants(cmd, load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                             sizeof(fc), &fc);
      for (uint32_t slice = 0; slice < array_size; ++slice) {
        if (slice != 0u) {
          dfn.vkCmdPushConstants(cmd, load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                 offsetof(LoadConstants, guest_offset), sizeof(fc.guest_offset),
                                 &fc.guest_offset);
          dfn.vkCmdPushConstants(cmd, load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                 offsetof(LoadConstants, host_offset), sizeof(fc.host_offset),
                                 &fc.host_offset);
        }
        dfn.vkCmdDispatch(cmd, group_x, group_y, fc.size_blocks[2]);
        fc.guest_offset += uint32_t(hl.slice_size_bytes);
        fc.host_offset += uint32_t(hl.slice_size_bytes);
      }
    }
  }

  VkBufferMemoryBarrier scratch_to_transfer{};
  scratch_to_transfer.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  scratch_to_transfer.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  scratch_to_transfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  scratch_to_transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  scratch_to_transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  scratch_to_transfer.buffer = scratch_buffer_;
  scratch_to_transfer.offset = 0;
  scratch_to_transfer.size = host_buffer_size;

  VkImageMemoryBarrier img_to_dst{};
  img_to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  img_to_dst.srcAccessMask =
      (entry.current_layout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0u : VK_ACCESS_SHADER_READ_BIT;
  img_to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  img_to_dst.oldLayout = entry.current_layout;
  img_to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  img_to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  img_to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  img_to_dst.image = entry.image;
  img_to_dst.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();

  const VkPipelineStageFlags img_src_stage =
      (entry.current_layout == VK_IMAGE_LAYOUT_UNDEFINED)
          ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
          : (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | img_src_stage,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &scratch_to_transfer,
                           1, &img_to_dst);

  std::vector<VkBufferImageCopy> regions(level_last - level_first + 1u);
  for (uint32_t level = level_first; level <= level_last; ++level) {
    VkBufferImageCopy& r = regions[level - level_first];
    const HostLayout& hl =
        (level != 0u) ? host_layout_mips[std::min(level, level_packed)] : host_layout_base;
    r.bufferOffset = hl.offset_bytes;
    if (level >= level_packed) {
      uint32_t off_bx = 0;
      uint32_t off_by = 0;
      uint32_t off_z = 0;
      texture_util::GetPackedMipOffset(width, height, depth, key.format, level, off_bx, off_by,
                                       off_z);
      if (!host_fmt.block_compressed) {
        off_bx *= block_w;
        off_by *= block_h;
      }
      r.bufferOffset +=
          VkDeviceSize(load_info.bytes_per_host_block) *
          (off_bx + VkDeviceSize(hl.x_pitch_blocks) *
                        (off_by + VkDeviceSize(hl.y_pitch_blocks) * VkDeviceSize(off_z)));
    }
    r.bufferRowLength = hl.x_pitch_blocks * host_block_w;
    r.bufferImageHeight = hl.y_pitch_blocks * host_block_h;
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.mipLevel = level;
    r.imageSubresource.baseArrayLayer = 0;
    r.imageSubresource.layerCount = array_size;
    r.imageOffset = {0, 0, 0};
    r.imageExtent.width = std::max(width >> level, UINT32_C(1));
    r.imageExtent.height = std::max(height >> level, UINT32_C(1));
    r.imageExtent.depth = std::max(depth >> level, UINT32_C(1));
  }
  dfn.vkCmdCopyBufferToImage(cmd, scratch_buffer_, entry.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                             regions.data());

  VkImageMemoryBarrier img_to_sampled{};
  img_to_sampled.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  img_to_sampled.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  img_to_sampled.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  img_to_sampled.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  img_to_sampled.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  img_to_sampled.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  img_to_sampled.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  img_to_sampled.image = entry.image;
  img_to_sampled.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &img_to_sampled);

  entry.current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  return true;
}

bool TextureManager::UploadTextureData(TextureEntry& entry, VkCommandBuffer external_cmd,
                                       uint64_t external_submission) {
  if (!initialized_ || !vulkan_device_ || !submission_tracker_) {
    return false;
  }

  std::vector<size_t> allocated_descs;
  auto free_descs_immediately = [&]() {
    if (load_desc_pool_) {
      for (size_t idx : allocated_descs) {
        load_desc_pool_->Free(idx);
      }
    }
    allocated_descs.clear();
  };

  if (external_cmd != VK_NULL_HANDLE) {
    if (pre_record_hook_) {
      pre_record_hook_();
    }
    if (!RecordUploadCommands(entry, external_cmd, external_submission, allocated_descs)) {
      free_descs_immediately();
      return false;
    }
    for (size_t idx : allocated_descs) {
      pending_desc_frees_.push_back({idx, external_submission});
    }
    entry.last_usage_submission = external_submission;
    return true;
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  UploadCommandSlot& slot = upload_slots_[next_upload_slot_];
  next_upload_slot_ = (next_upload_slot_ + 1) % kUploadSlotCount;
  if (slot.submission_index > 0) {
    submission_tracker_->AwaitSubmissionCompletion(slot.submission_index);
  }
  Reclaim(submission_tracker_->UpdateAndGetCompletedSubmission());

  if (dfn.vkResetCommandPool(device, slot.pool, 0) != VK_SUCCESS) {
    return false;
  }

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (dfn.vkBeginCommandBuffer(slot.cmd, &begin_info) != VK_SUCCESS) {
    return false;
  }

  const uint64_t sub_idx = submission_tracker_->GetCurrentSubmission();
  if (!RecordUploadCommands(entry, slot.cmd, sub_idx, allocated_descs)) {
    dfn.vkEndCommandBuffer(slot.cmd);
    free_descs_immediately();
    return false;
  }

  if (dfn.vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    free_descs_immediately();
    return false;
  }

  if (upload_buffer_pool_) {
    upload_buffer_pool_->FlushWrites();
  }

  auto fence_acq = submission_tracker_->AcquireFenceToAdvanceSubmission();
  if (!fence_acq.fence()) {
    fence_acq.SubmissionFailedOrDropped();
    free_descs_immediately();
    return false;
  }

  VkSubmitInfo submit_info{};
  submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &slot.cmd;

  VkResult res;
  {
    const auto queue_acq =
        vulkan_device_->AcquireQueue(vulkan_device_->queue_family_graphics_compute(), 0);
    res = dfn.vkQueueSubmit(queue_acq.queue(), 1, &submit_info, fence_acq.fence());
  }
  if (res != VK_SUCCESS) {
    fence_acq.SubmissionFailedOrDropped();
    free_descs_immediately();
    return false;
  }

  slot.submission_index = sub_idx;
  entry.last_usage_submission = sub_idx;
  for (size_t idx : allocated_descs) {
    pending_desc_frees_.push_back({idx, sub_idx});
  }
  return true;
}

TextureHandle TextureManager::ResolveFetchConstant(const xenos::xe_gpu_texture_fetch_t& fetch,
                                                   VkCommandBuffer external_cmd,
                                                   uint64_t external_submission,
                                                   const FetchDiagContext* diag) {
  TextureHandle out{};
  if (!initialized_ || !vulkan_device_ || !submission_tracker_) {
    ++total_resolve_calls_;
    return out;
  }

  // A fetch slot that is not a texture fetch constant is not a texture we failed
  // to support: D3D9 leaves released / unbound texture stages (and slots reused
  // for vertex fetch constants) with type kInvalidTexture/kInvalidVertex/kVertex
  // while the shader may still reference the slot from a branch that is not
  // taken. The SDK xenos texture cache binds the null texture for these too
  // (BindingInfoFromFetchConstant returns an invalid key), so bind null silently
  // and keep them out of invalid_fetch.
  if (fetch.type != xenos::FetchConstantType::kTexture) {
    ++total_resolve_calls_;
    ++total_unbound_fetch_;
    RecordFetchRejectLocked(fetch, FetchRejectReason::kNotTexture, diag);
    return out;
  }

  static_assert(sizeof(xenos::xe_gpu_texture_fetch_t) == sizeof(uint32_t) * 6);
  std::array<uint32_t, 6> fetch_dwords;
  std::memcpy(fetch_dwords.data(), &fetch, sizeof(fetch_dwords));
  uint32_t fast_hash = fetch_dwords[0] ^ (fetch_dwords[1] * 0x9E3779B1u) ^
                       (fetch_dwords[2] * 0x85EBCA77u) ^ (fetch_dwords[3] * 0xC2B2AE3Du) ^
                       (fetch_dwords[4] * 0x27D4EB2Fu) ^ (fetch_dwords[5] * 0x165667B1u);
  fast_hash ^= fast_hash >> 16;
  FastResolveEntry& fast = fast_resolve_[fast_hash & (kFastResolveCacheSize - 1u)];
  if (fast.entry && fast.dwords == fetch_dwords) {
    // Same conditions under which the full path below neither uploads nor rehashes.
    TextureEntry& e = *fast.entry;
    if (e.uploaded && !e.invalidated && e.gpu_resident == fast.gpu_resident &&
        e.resolved_rb_swapped == fast.resolved_rb_swapped && e.image == fast.handle.image) {
      bool clean = e.gpu_resident;
      if (!clean) {
        clean = use_texture_watch_
                    ? (e.watched &&
                       watcher_->IsPageRangesCleanFast(
                           e.key.base_page, e.guest_layout.base.level_data_extent_bytes,
                           e.key.mip_page, e.guest_layout.mips_total_extent_bytes,
                           e.watch_epoch, e.checked_epoch))
                    : e.last_validated_frame == current_frame_;
      }
      if (clean) {
        ++total_resolve_calls_;
        ++total_cache_hits_;
        ++total_fast_hits_;
        return fast.handle;
      }
    }
  }
  ++total_resolve_calls_;

  TextureKey key;
  uint8_t swizzled_signs = 0;
  uint8_t mip_min_level = 0;
  FetchRejectReason reject_reason = FetchRejectReason::kNotTexture;
  if (!BuildTextureKey(fetch, key, swizzled_signs, &reject_reason, &mip_min_level)) {
    ++total_invalid_fetch_;
    RecordFetchRejectLocked(fetch, reject_reason, diag);
    return out;
  }

  const bool uses_unsigned = texture_util::IsAnySignNotSigned(swizzled_signs);
  const bool uses_signed = texture_util::IsAnySignSigned(swizzled_signs);
  if (IsSignedVersionSeparateForFormat(key) && !uses_unsigned && uses_signed) {
    key.signed_separate = 1;
  }

  TextureEntry* entry = FindOrCreateEntry(key, {1u, 1u}, /*exact_scale=*/false);
  if (!entry) {
    ++total_upload_failures_;
    return out;
  }

  const bool use_watch = use_texture_watch_;
  bool needs_upload = !entry->uploaded || entry->invalidated;
  bool hash_changed = false;
  bool dirty_from_watch = false;
  uint32_t detected_dirty_pages = 0;
  uint32_t detected_dirty_first_off = 0;
  if (!needs_upload && !entry->gpu_resident) {
    if (use_watch) {
      if (IsEntryDirty(*entry)) {
        needs_upload = true;
        hash_changed = true;
        dirty_from_watch = true;
        ++stat_dirty_uploads_;
        detected_dirty_pages = last_dirty_page_count_;
        const uint32_t dirty_base_page =
            last_dirty_is_mips_ ? uint32_t(key.mip_page) : uint32_t(key.base_page);
        detected_dirty_first_off =
            (last_dirty_first_page_ != UINT32_MAX && last_dirty_first_page_ >= dirty_base_page)
                ? (last_dirty_first_page_ - dirty_base_page) << 12
                : 0u;
      }
    } else if (entry->last_validated_frame != current_frame_) {
      const auto t0 = std::chrono::steady_clock::now();
      const uint64_t fp = ComputeContentFingerprint(*entry);
      stat_hash_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count());
      entry->last_validated_frame = current_frame_;
      if (fp != entry->content_hash) {
        needs_upload = true;
        hash_changed = true;
      }
    }
  }

  if (needs_upload) {
    uint64_t dirty_fingerprint = 0;
    bool content_unchanged = false;
    if (use_watch) {
      // Arm before reading guest memory so no CPU write can slip between upload and watch.
      ArmEntry(*entry);
      if (dirty_from_watch && entry->content_hash != 0u) {
        // A watched page was written, but the write may have changed only padding, unrelated
        // memory in the same watch block, or the guest may have regenerated identical data
        // (SSX rewrites its 32x32x32 linear 3D LUT volumes every frame). Hashing the extent
        // before uploading avoids redundant uploads of unchanged contents.
        const auto hash_t0 = std::chrono::steady_clock::now();
        dirty_fingerprint = ComputeContentFingerprint(*entry);
        stat_hash_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - hash_t0)
                                      .count());
        content_unchanged = dirty_fingerprint == entry->content_hash;
      }
    }
    if (content_unchanged) {
      ++stat_identical_skips_;
      hash_changed = false;
      entry->last_validated_frame = current_frame_;
      entry->uploaded = true;
      entry->invalidated = false;
      ++total_cache_hits_;
      ++total_identical_skips_;
    } else {
      if (REXCVAR_GET(ssx_native_texture_stats) && dirty_from_watch &&
          stat_dirty_log_budget_ > 0) {
        --stat_dirty_log_budget_;
        REXLOG_INFO(
            "TexStats: dirty re-upload {}x{}x{} {} fmt={} tiled={} pitch={} base_page={:#x} "
            "base_bytes={} mips_bytes={} dirty_pages={} dirty_first_off={:#x}",
            key.GetWidth(), key.GetHeight(), key.GetDepthOrArraySize(),
            DimensionShortName(key.dimension, key.GetDepthOrArraySize()),
            FormatInfo::Get(key.format)->name, uint32_t(key.tiled), key.pitch << 5,
            uint32_t(key.base_page), entry->guest_layout.base.level_data_extent_bytes,
            entry->guest_layout.mips_total_extent_bytes, detected_dirty_pages,
            detected_dirty_first_off);
      }
      if (entry->scale_x > 1u || entry->scale_y > 1u) {
        entry = FindOrCreateEntry(key, {1u, 1u}, /*exact_scale=*/true);
        if (!entry) {
          std::lock_guard stats_lock(stats_mutex_);
          ++total_upload_failures_;
          return out;
        }
      }
      const auto upload_t0 = std::chrono::steady_clock::now();
      const bool upload_ok = UploadTextureData(*entry, external_cmd, external_submission);
      stat_upload_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - upload_t0)
                                      .count());
      ++stat_uploads_;
      if (!upload_ok) {
        ++total_upload_failures_;
        return out;
      }
      if (!use_watch) {
        entry->content_hash = ComputeContentFingerprint(*entry);
      } else if (dirty_from_watch && entry->content_hash != 0u) {
        entry->content_hash = dirty_fingerprint;
      } else {
        entry->content_hash = ComputeContentFingerprint(*entry);
      }
      entry->last_validated_frame = current_frame_;
      entry->uploaded = true;
      entry->invalidated = false;
      entry->resolved_rb_swapped = false;

      ++uploads_by_format_[uint32_t(key.format) & 0x3Fu];
      if (hash_changed) {
        ++total_reuploads_hash_changed_;
      }
    }
  } else {
    ++total_cache_hits_;
  }

  const auto& host_pair = GetHostFormatPair(key);
  uint32_t effective_host_swizzle = host_pair.swizzle;
  if (entry->gpu_resident && entry->resolved_rb_swapped) {
    // Undo Xenos copy_dest_swap=1 that host-to-host resolve copy/blit omitted:
    // swap host swizzle slots 0 (R) and 2 (B) before applying fetch.swizzle.
    const uint32_t s0 = effective_host_swizzle & 7u;
    const uint32_t s2 = (effective_host_swizzle >> 6) & 7u;
    effective_host_swizzle = (effective_host_swizzle & ~((7u) | (7u << 6))) | s2 | (s0 << 6);
  }
  const uint32_t host_swizzle = GuestToHostSwizzle(fetch.swizzle, effective_host_swizzle);
  const bool is_array =
      key.dimension == xenos::DataDimension::k1D ||
      key.dimension == xenos::DataDimension::k2DOrStacked;

  if (uses_unsigned && host_pair.format_unsigned.format != VK_FORMAT_UNDEFINED) {
    out.view_unsigned = GetOrCreateView(*entry, false, host_swizzle, is_array);
  }
  if (uses_signed && host_pair.format_signed.format != VK_FORMAT_UNDEFINED &&
      (!IsSignedVersionSeparateForFormat(key) || key.signed_separate)) {
    out.view_signed = GetOrCreateView(*entry, true, host_swizzle, is_array);
  }
  if (out.view_unsigned == VK_NULL_HANDLE && out.view_signed == VK_NULL_HANDLE) {
    const bool fallback_signed = (host_pair.format_unsigned.format == VK_FORMAT_UNDEFINED);
    out.view_unsigned = GetOrCreateView(*entry, fallback_signed, host_swizzle, is_array);
  }

  out.image = entry->image;
  out.host_format_unsigned = entry->format_unsigned;
  out.host_format_signed = entry->format_signed;
  out.host_swizzle = host_swizzle;
  out.swizzled_signs = swizzled_signs;
  out.width = entry->host_width;
  out.height = entry->host_height;
  out.scale_x = entry->scale_x;
  out.scale_y = entry->scale_y;
  out.depth_or_layers = key.GetDepthOrArraySize();
  out.mip_levels = key.mip_max_level + 1u;
  out.mip_min_level = mip_min_level;
  out.mip_max_level = uint8_t(key.mip_max_level);
  out.dimension = key.dimension;
  out.guest_format = key.format;
  out.tiled = key.tiled != 0;
  out.is_valid = (out.image != VK_NULL_HANDLE) &&
                 (out.view_unsigned != VK_NULL_HANDLE || out.view_signed != VK_NULL_HANDLE);
  if (out.is_valid && entry->uploaded && !entry->invalidated) {
    fast.dwords = fetch_dwords;
    fast.entry = entry;
    fast.handle = out;
    fast.gpu_resident = entry->gpu_resident;
    fast.resolved_rb_swapped = entry->resolved_rb_swapped;
  }
  return out;
}

bool TextureManager::ReadbackEntryLevel(TextureEntry& entry, uint32_t level, uint32_t layer,
                                        int32_t z, uint32_t w, uint32_t h,
                                        size_t& copy_bytes_out) {
  const VkFormat vk_fmt = entry.image_format;
  size_t copy_bytes = 0;
  switch (vk_fmt) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
    case VK_FORMAT_BC4_UNORM_BLOCK:
      copy_bytes = size_t((w + 3u) / 4u) * size_t((h + 3u) / 4u) * 8u;
      break;
    case VK_FORMAT_BC2_UNORM_BLOCK:
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC5_UNORM_BLOCK:
      copy_bytes = size_t((w + 3u) / 4u) * size_t((h + 3u) / 4u) * 16u;
      break;
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
      copy_bytes = size_t(w) * size_t(h) * 1u;
      break;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT:
      copy_bytes = size_t(w) * size_t(h) * 2u;
      break;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
      copy_bytes = size_t(w) * size_t(h) * 4u;
      break;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
      copy_bytes = size_t(w) * size_t(h) * 8u;
      break;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
      copy_bytes = size_t(w) * size_t(h) * 16u;
      break;
    default:
      return false;
  }

  if (copy_bytes == 0 || !EnsureReadbackBuffer(copy_bytes)) {
    return false;
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  UploadCommandSlot& slot = upload_slots_[next_upload_slot_];
  next_upload_slot_ = (next_upload_slot_ + 1) % kUploadSlotCount;
  if (slot.submission_index > 0) {
    submission_tracker_->AwaitSubmissionCompletion(slot.submission_index);
  }
  if (dfn.vkResetCommandPool(device, slot.pool, 0) != VK_SUCCESS) {
    return false;
  }

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (dfn.vkBeginCommandBuffer(slot.cmd, &begin_info) != VK_SUCCESS) {
    return false;
  }

  VkImageMemoryBarrier to_src{};
  to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_src.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
  to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  to_src.oldLayout = entry.current_layout;
  to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_src.image = entry.image;
  to_src.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  dfn.vkCmdPipelineBarrier(slot.cmd,
                           VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);

  VkBufferImageCopy region{};
  region.bufferOffset = 0;
  region.bufferRowLength = 0;
  region.bufferImageHeight = 0;
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.mipLevel = level;
  region.imageSubresource.baseArrayLayer = layer;
  region.imageSubresource.layerCount = 1;
  region.imageOffset = {0, 0, z};
  region.imageExtent = {w, h, 1};
  dfn.vkCmdCopyImageToBuffer(slot.cmd, entry.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             readback_buffer_, 1, &region);

  VkImageMemoryBarrier to_sampled{};
  to_sampled.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_sampled.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  to_sampled.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  to_sampled.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  to_sampled.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  to_sampled.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_sampled.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_sampled.image = entry.image;
  to_sampled.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();

  VkBufferMemoryBarrier to_host{};
  to_host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  to_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  to_host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_host.buffer = readback_buffer_;
  to_host.offset = 0;
  to_host.size = copy_bytes;

  dfn.vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 1, &to_host, 1, &to_sampled);

  if (dfn.vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    return false;
  }

  const uint64_t sub_idx = submission_tracker_->GetCurrentSubmission();
  auto fence_acq = submission_tracker_->AcquireFenceToAdvanceSubmission();
  if (!fence_acq.fence()) {
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }

  VkSubmitInfo submit_info{};
  submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &slot.cmd;
  VkResult res;
  {
    const auto queue_acq =
        vulkan_device_->AcquireQueue(vulkan_device_->queue_family_graphics_compute(), 0);
    res = dfn.vkQueueSubmit(queue_acq.queue(), 1, &submit_info, fence_acq.fence());
  }
  if (res != VK_SUCCESS) {
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }
  slot.submission_index = sub_idx;
  entry.current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  submission_tracker_->AwaitSubmissionCompletion(sub_idx);

  if (!(vulkan_device_->memory_types().host_coherent &
        (uint32_t(1) << readback_buffer_memory_type_))) {
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = readback_buffer_memory_;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    dfn.vkInvalidateMappedMemoryRanges(device, 1, &range);
  }
  copy_bytes_out = copy_bytes;
  return true;
}

bool TextureManager::DumpTextureMip0ToPng(TextureEntry& entry, uint32_t host_swizzle) {
  if (!entry.supports_transfer_src || entry.image == VK_NULL_HANDLE || entry.key.base_page == 0u) {
    return false;
  }

  const TextureKey& key = entry.key;
  const VkFormat vk_fmt = entry.image_format;

  const uint32_t w = entry.host_width;
  const uint32_t h = entry.host_height;
  size_t copy_bytes = 0;
  if (!ReadbackEntryLevel(entry, 0, 0, 0, w, h, copy_bytes)) {
    return false;
  }

  const auto* raw = static_cast<const uint8_t*>(readback_mapped_);
  bool all_zero = true;
  for (size_t i = 0; i < copy_bytes; ++i) {
    if (raw[i] != 0) {
      all_zero = false;
      break;
    }
  }
  entry.dump_attempted = true;
  entry.last_dump_attempt_hash = entry.content_hash;
  if (all_zero) {
    std::lock_guard stats_lock(stats_mutex_);
    ++dump_skipped_all_zero_;
    return false;
  }

  std::vector<uint8_t> rgba;
  if (!DecodeReadbackToRgba8(vk_fmt, w, h, raw, copy_bytes, host_swizzle, rgba)) {
    std::lock_guard stats_lock(stats_mutex_);
    ++dump_readback_failures_;
    return false;
  }

  if (!dump_dir_created_) {
    std::error_code ec;
    std::filesystem::create_directories(dump_dir_, ec);
    if (ec) {
      REXLOG_ERROR("TextureManager: Failed to create dump dir '{}': {}", dump_dir_.string(),
                   ec.message());
      return false;
    }
    dump_dir_created_ = true;
  }

  char fname[256];
  const std::string fmt_name = SanitizeFilenameToken(FormatInfo::Get(key.format)->name);
  std::snprintf(fname, sizeof(fname), "tex_%03u_%s_%s_%ux%u_%s_0x%08X.png", dumped_png_count_,
                DimensionShortName(key.dimension, key.GetDepthOrArraySize()), fmt_name.c_str(), w,
                h, key.tiled ? "T" : "L", key.base_page << 12);
  const std::filesystem::path out_path = dump_dir_ / fname;
  if (!WriteRgba8Png(out_path, w, h, rgba.data())) {
    REXLOG_ERROR("TextureManager: Failed to write PNG '{}'", out_path.string());
    return false;
  }

  dumped_keys_.insert(key);
  ++dumped_png_count_;
  REXLOG_INFO("TextureManager: Dumped [{}] {}", dumped_png_count_, out_path.string());
  return true;
}

void TextureManager::InspectAndDumpBoundTextures(uint8_t* base, uint32_t dev) {
  if (!initialized_ || !base || !IsPlausibleGuestAddr(dev)) {
    return;
  }
  for (uint32_t slot = 0; slot < kGuestTextureSlotCount; ++slot) {
    const uint32_t d0 = LoadGuestU32(base, dev + 1152u + slot * 24u);
    if ((d0 & 0x3u) != uint32_t(xenos::FetchConstantType::kTexture)) {
      continue;
    }
    const xenos::xe_gpu_texture_fetch_t fetch = ReadFetchConstantFromDevice(base, dev, slot);
    const TextureHandle handle = ResolveFetchConstant(fetch);
    if (!handle.is_valid || !dump_enabled_ || dumped_png_count_ >= kMaxDumpedTextures) {
      continue;
    }

    TextureKey key;
    uint8_t swizzled_signs = 0;
    if (!BuildTextureKey(fetch, key, swizzled_signs) || key.base_page == 0u) {
      continue;
    }
    const bool uses_unsigned = texture_util::IsAnySignNotSigned(swizzled_signs);
    const bool uses_signed = texture_util::IsAnySignSigned(swizzled_signs);
    if (IsSignedVersionSeparateForFormat(key) && !uses_unsigned && uses_signed) {
      key.signed_separate = 1;
    }

    if (dumped_keys_.find(key) != dumped_keys_.end()) {
      continue;
    }
    auto it = textures_.find(key);
    if (it != textures_.end()) {
      if (!(it->second.dump_attempted &&
            it->second.last_dump_attempt_hash == it->second.content_hash)) {
        DumpTextureMip0ToPng(it->second, handle.host_swizzle);
      }
    }
  }
}

void TextureManager::InvalidatePhysicalRange(uint32_t phys_start, uint32_t length) {
  if (length == 0u) {
    return;
  }
  const uint32_t first_page = (phys_start & 0x1FFFFFFFu) >> 12;
  const uint32_t last_page =
      ((std::min<uint64_t>(uint64_t(phys_start & 0x1FFFFFFFu) + length - 1u, 0x1FFFFFFFull)) >>
       12);

  for (auto& [key, entry] : textures_) {
    if (entry.gpu_resident) {
      continue;
    }
    if (key.base_page != 0u && entry.guest_layout.base.level_data_extent_bytes > 0u) {
      const uint32_t end_page =
          key.base_page + ((entry.guest_layout.base.level_data_extent_bytes - 1u) >> 12);
      if (last_page >= key.base_page && first_page <= end_page) {
        entry.invalidated = true;
        continue;
      }
    }
    if (key.mip_page != 0u && entry.guest_layout.mips_total_extent_bytes > 0u) {
      const uint32_t end_page =
          key.mip_page + ((entry.guest_layout.mips_total_extent_bytes - 1u) >> 12);
      if (last_page >= key.mip_page && first_page <= end_page) {
        entry.invalidated = true;
      }
    }
  }
}

void TextureManager::MarkGpuResident(uint32_t phys_base, bool is_gpu_resident) {
  const uint32_t base_page = (phys_base & 0x1FFFFFFFu) >> 12;
  for (auto& [key, entry] : textures_) {
    if (key.base_page == base_page) {
      entry.gpu_resident = is_gpu_resident;
    }
  }
}

namespace {

void ExtractFetchExtent(const xenos::xe_gpu_texture_fetch_t& fetch, uint32_t& w_out,
                        uint32_t& h_out) noexcept {
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
      w_out = fetch.size_1d.width + 1u;
      h_out = 1u;
      break;
    case xenos::DataDimension::k3D:
      w_out = fetch.size_3d.width + 1u;
      h_out = fetch.size_3d.height + 1u;
      break;
    default:
      w_out = fetch.size_2d.width + 1u;
      h_out = fetch.size_2d.height + 1u;
      break;
  }
}

uint32_t HostFormatTexelBytes(VkFormat format) {
  switch (format) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
      return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
      return 2;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
      return 4;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
      return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
      return 16;
    default:
      return 0;
  }
}

}  // namespace

RtScale TextureManager::GetResolvedTextureScale(const TextureKey& key) const noexcept {
  if (resolution_scale_ <= 1u) {
    return {1u, 1u};
  }
  if (key.dimension != xenos::DataDimension::k2DOrStacked || key.GetDepthOrArraySize() != 1u) {
    return {1u, 1u};
  }
  if (!IsScreenProportionalSize(key.GetWidth(), key.GetHeight())) {
    return {1u, 1u};
  }
  return {resolution_scale_, resolution_scale_};
}

bool TextureManager::IsGpuResident(const xenos::xe_gpu_texture_fetch_t& fetch) const {
  TextureKey key;
  uint8_t signs = 0;
  if (!BuildTextureKey(fetch, key, signs)) {
    return false;
  }
  auto it = textures_.find(key);
  return it != textures_.end() && it->second.gpu_resident;
}

const char* TextureManager::ResolveFailureReasonName(ResolveFailureReason reason) noexcept {
  switch (reason) {
    case ResolveFailureReason::kCommandBufferFailure:
      return "cmd_buffer_failure";
    case ResolveFailureReason::kUnsupportedColorRtIndex:
      return "unsupported_color_rt_idx";
    case ResolveFailureReason::kMissingSourceRt:
      return "missing_src_rt";
    case ResolveFailureReason::kSourceRectOutOfBounds:
      return "src_rect_oob";
    case ResolveFailureReason::kInvalidDestFetch:
      return "invalid_dest_fetch";
    case ResolveFailureReason::kDestCreateFailed:
      return "dest_create_failed";
    case ResolveFailureReason::kDestLevelOutOfBounds:
      return "dest_level_oob";
    case ResolveFailureReason::kDestSliceOutOfBounds:
      return "dest_slice_oob";
    case ResolveFailureReason::kDestRectOutOfBounds:
      return "dest_rect_oob";
    case ResolveFailureReason::kUnsupportedFormat:
      return "unsupported_format";
    case ResolveFailureReason::kScratchAllocFailed:
      return "scratch_alloc_failed";
    default:
      return "unknown";
  }
}

void TextureManager::RecordResolveFailure(const ResolveFailureKey& key) {
  ++resolve_failures_;
  if (key.reason < uint32_t(ResolveFailureReason::kCount)) {
    ++resolve_failures_by_reason_[key.reason];
  }
  const uint64_t count = ++resolve_failure_signatures_[key];
  if (count == 1) {
    const FormatInfo* fmt_info = FormatInfo::Get(key.dst_guest_format & 0x3Fu);
    REXLOG_WARN(
        "TextureManager: resolve failed [{}] src={}{} vk_fmt={} ({}x{}) -> dst={}({}) "
        "vk_fmt={} ({}x{} level {})",
        ResolveFailureReasonName(ResolveFailureReason(key.reason)),
        key.src_is_depth ? "DS" : "RT", key.src_multisampled ? " (MSAA)" : "", key.src_vk_format,
        key.src_width, key.src_height, fmt_info ? fmt_info->name : "unknown",
        key.dst_guest_format, key.dst_vk_format, key.dst_width, key.dst_height, key.level);
  }
}

bool TextureManager::RecordResolveCopy(const ResolveCopyRequest& req, VkCommandBuffer cmd,
                                       uint64_t submission) {
  const bool src_is_depth = (req.src_aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
  const bool src_is_color = (req.src_aspect & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
  uint32_t fetch_w = 0, fetch_h = 0;
  ExtractFetchExtent(req.fetch, fetch_w, fetch_h);

  auto fail = [&](ResolveFailureReason reason, uint32_t dst_guest_fmt, VkFormat dst_vk_fmt,
                  uint32_t dst_w, uint32_t dst_h) -> bool {
    ResolveFailureKey fkey{};
    fkey.reason = uint32_t(reason);
    fkey.src_is_depth = src_is_depth ? 1u : 0u;
    fkey.src_multisampled = req.src_multisampled ? 1u : 0u;
    fkey.src_vk_format = uint32_t(req.src_format);
    fkey.dst_guest_format = dst_guest_fmt;
    fkey.dst_vk_format = uint32_t(dst_vk_fmt);
    fkey.src_width = req.src_guest_width;
    fkey.src_height = req.src_guest_height;
    fkey.dst_width = dst_w;
    fkey.dst_height = dst_h;
    fkey.level = req.level;
    RecordResolveFailure(fkey);
    return false;
  };

  const uint32_t raw_dst_fmt = uint32_t(GetBaseFormat(req.fetch.format));
  if (!initialized_ || cmd == VK_NULL_HANDLE || req.src_image == VK_NULL_HANDLE) {
    return fail(ResolveFailureReason::kCommandBufferFailure, raw_dst_fmt, VK_FORMAT_UNDEFINED,
                fetch_w, fetch_h);
  }
  if (req.guest_width == 0 || req.guest_height == 0) {
    return fail(ResolveFailureReason::kSourceRectOutOfBounds, raw_dst_fmt, VK_FORMAT_UNDEFINED,
                fetch_w, fetch_h);
  }

  TextureKey key;
  uint8_t signs = 0;
  if (!BuildTextureKey(req.fetch, key, signs)) {
    return fail(ResolveFailureReason::kInvalidDestFetch, raw_dst_fmt, VK_FORMAT_UNDEFINED, fetch_w,
                fetch_h);
  }
  const RtScale dst_scale = GetResolvedTextureScale(key);
  TextureEntry* entry = FindOrCreateEntry(key, dst_scale, /*exact_scale=*/true);
  if (!entry) {
    const auto& host_pair = GetHostFormatPair(key);
    return fail(ResolveFailureReason::kDestCreateFailed, uint32_t(key.format),
                host_pair.format_unsigned.format, key.GetWidth(), key.GetHeight());
  }

  const VkFormat dst_format = entry->image_format;
  const uint32_t dst_w = key.GetWidth();
  const uint32_t dst_h = key.GetHeight();
  if (req.level > key.mip_max_level) {
    return fail(ResolveFailureReason::kDestLevelOutOfBounds, uint32_t(key.format), dst_format,
                dst_w, dst_h);
  }
  const bool is_3d = key.dimension == xenos::DataDimension::k3D;
  const uint32_t guest_mip_w = std::max(dst_w >> req.level, 1u);
  const uint32_t guest_mip_h = std::max(dst_h >> req.level, 1u);
  const uint32_t depth_or_layers = is_3d ? std::max(key.GetDepthOrArraySize() >> req.level, 1u)
                                         : key.GetDepthOrArraySize();
  if (req.slice >= depth_or_layers) {
    return fail(ResolveFailureReason::kDestSliceOutOfBounds, uint32_t(key.format), dst_format,
                dst_w, dst_h);
  }
  if (req.guest_dst_x < 0 || req.guest_dst_y < 0 || uint32_t(req.guest_dst_x) >= guest_mip_w ||
      uint32_t(req.guest_dst_y) >= guest_mip_h) {
    return fail(ResolveFailureReason::kDestRectOutOfBounds, uint32_t(key.format), dst_format,
                dst_w, dst_h);
  }
  const uint32_t copy_guest_w =
      std::min(req.guest_width, guest_mip_w - uint32_t(req.guest_dst_x));
  const uint32_t copy_guest_h =
      std::min(req.guest_height, guest_mip_h - uint32_t(req.guest_dst_y));
  if (!copy_guest_w || !copy_guest_h) {
    return fail(ResolveFailureReason::kDestRectOutOfBounds, uint32_t(key.format), dst_format,
                dst_w, dst_h);
  }

  const uint32_t sample_sx = std::max(req.sample_scale.x, 1u);
  const uint32_t sample_sy = std::max(req.sample_scale.y, 1u);
  const bool alias_downsample = sample_sx > 1u || sample_sy > 1u;
  HostRect2D host_src = ScaleGuestRectToHost(
      req.guest_src_x * int32_t(sample_sx), req.guest_src_y * int32_t(sample_sy),
      (req.guest_src_x + int32_t(copy_guest_w)) * int32_t(sample_sx),
      (req.guest_src_y + int32_t(copy_guest_h)) * int32_t(sample_sy), req.src_guest_width,
      req.src_guest_height, req.src_scale);
  VkFilter blit_filter = VK_FILTER_NEAREST;
  if (alias_downsample) {
    if (req.sample_select < 4u) {
      // Single sample: a nearest blit from a source extent one texel short of 2:1 samples
      // texel 2d of every 2-texel span (sample bit 0); offsetting by one texel samples 2d+1.
      // 4x MSAA stores sample s at (s & 1, s >> 1) of its 2x2 block, 2x MSAA at (0, s & 1).
      const uint32_t bit_x = sample_sx > 1u ? (req.sample_select & 1u) : 0u;
      const uint32_t bit_y =
          sample_sy > 1u ? (sample_sx > 1u ? (req.sample_select >> 1) & 1u
                                           : req.sample_select & 1u)
                         : 0u;
      if (sample_sx > 1u && host_src.width > 1u) {
        host_src.x += int32_t(bit_x);
        host_src.width -= 1u;
      }
      if (sample_sy > 1u && host_src.height > 1u) {
        host_src.y += int32_t(bit_y);
        host_src.height -= 1u;
      }
    } else {
      // Sample average: a linear 2:1 blit samples exactly between the two texels of a span.
      blit_filter = VK_FILTER_LINEAR;
    }
  }
  const uint32_t host_mip_w = std::max((dst_w * dst_scale.x) >> req.level, 1u);
  const uint32_t host_mip_h = std::max((dst_h * dst_scale.y) >> req.level, 1u);
  HostRect2D host_dst = ScaleGuestRectToHost(
      req.guest_dst_x, req.guest_dst_y, req.guest_dst_x + int32_t(copy_guest_w),
      req.guest_dst_y + int32_t(copy_guest_h), guest_mip_w, guest_mip_h, dst_scale);
  host_dst.width = std::min(host_dst.width, host_mip_w - uint32_t(host_dst.x));
  host_dst.height = std::min(host_dst.height, host_mip_h - uint32_t(host_dst.y));
  // Non-power-of-two mip rounding (e.g. 280x146 luminance pyramid mips 2, 4, 5, 8):
  // (guest_mip * S) can differ by 1-2 texels from Vulkan's ((guest_base * S) >> level).
  // For full-mip resolves into a scaled texture, fill the full host mip via linear blit.
  const bool full_mip_resolve =
      req.level > 0u && req.guest_dst_x == 0 && req.guest_dst_y == 0 &&
      copy_guest_w == guest_mip_w && copy_guest_h == guest_mip_h &&
      (dst_scale.x > 1u || dst_scale.y > 1u);
  if (full_mip_resolve) {
    host_dst.x = 0;
    host_dst.y = 0;
    host_dst.width = host_mip_w;
    host_dst.height = host_mip_h;
    if (!alias_downsample &&
        (host_src.width != host_dst.width || host_src.height != host_dst.height)) {
      blit_filter = VK_FILTER_LINEAR;
    }
  }
  if (!host_src.width || !host_src.height || !host_dst.width || !host_dst.height) {
    return fail(ResolveFailureReason::kDestRectOutOfBounds, uint32_t(key.format), dst_format,
                dst_w, dst_h);
  }

  const bool same_host_extent =
      (host_src.width == host_dst.width && host_src.height == host_dst.height);
  const uint32_t src_bytes = HostFormatTexelBytes(req.src_format);
  const uint32_t dst_bytes = HostFormatTexelBytes(dst_format);
  enum class Mode { kCopy, kResolve, kBlit, kDepthBufferCopy, kNone } mode = Mode::kNone;
  if (src_is_color) {
    if (req.src_multisampled) {
      if (req.src_format == dst_format && same_host_extent) {
        mode = Mode::kResolve;
      }
    } else if (req.src_format == dst_format && src_bytes != 0 && same_host_extent) {
      mode = Mode::kCopy;
    } else if (src_bytes && dst_bytes) {
      const auto& ifn = vulkan_device_->vulkan_instance()->functions();
      VkFormatProperties src_props{};
      VkFormatProperties dst_props{};
      ifn.vkGetPhysicalDeviceFormatProperties(vulkan_device_->physical_device(), req.src_format,
                                              &src_props);
      ifn.vkGetPhysicalDeviceFormatProperties(vulkan_device_->physical_device(), dst_format,
                                              &dst_props);
      if ((src_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
          (dst_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        mode = Mode::kBlit;
        if (blit_filter == VK_FILTER_LINEAR &&
            !(src_props.optimalTilingFeatures &
              VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
          blit_filter = VK_FILTER_NEAREST;
        }
      }
    }
  } else if (src_is_depth && !req.src_multisampled && same_host_extent &&
             (req.src_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
              req.src_format == VK_FORMAT_D32_SFLOAT) &&
             dst_format == VK_FORMAT_R32_SFLOAT) {
    mode = Mode::kDepthBufferCopy;
  }
  if (mode == Mode::kNone) {
    return fail(ResolveFailureReason::kUnsupportedFormat, uint32_t(key.format), dst_format, dst_w,
                dst_h);
  }

  const auto& dfn = vulkan_device_->functions();
  const VkImageSubresourceLayers src_layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  const VkImageSubresourceLayers dst_layers{VK_IMAGE_ASPECT_COLOR_BIT, req.level,
                                            is_3d ? 0u : req.slice, 1};
  const int32_t dst_z = is_3d ? int32_t(req.slice) : 0;

  VkDeviceSize depth_copy_bytes = 0;
  if (mode == Mode::kDepthBufferCopy) {
    depth_copy_bytes = VkDeviceSize(host_src.width) * VkDeviceSize(host_src.height) * sizeof(float);
    if (!EnsureScratchBuffer(depth_copy_bytes)) {
      return fail(ResolveFailureReason::kScratchAllocFailed, uint32_t(key.format), dst_format,
                  dst_w, dst_h);
    }

    VkBufferMemoryBarrier scratch_to_write{};
    scratch_to_write.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    scratch_to_write.srcAccessMask =
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    scratch_to_write.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    scratch_to_write.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    scratch_to_write.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    scratch_to_write.buffer = scratch_buffer_;
    scratch_to_write.offset = 0;
    scratch_to_write.size = depth_copy_bytes;
    dfn.vkCmdPipelineBarrier(
        cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &scratch_to_write, 0, nullptr);

    VkBufferImageCopy img_to_buf{};
    img_to_buf.bufferOffset = 0;
    img_to_buf.bufferRowLength = 0;
    img_to_buf.bufferImageHeight = 0;
    img_to_buf.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    img_to_buf.imageOffset = {host_src.x, host_src.y, 0};
    img_to_buf.imageExtent = {host_src.width, host_src.height, 1};
    dfn.vkCmdCopyImageToBuffer(cmd, req.src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               scratch_buffer_, 1, &img_to_buf);
  }

  // The destination was last sampled by draws / the present compute (or written by a
  // previous resolve or upload, whose barriers end in those stages).
  constexpr VkPipelineStageFlags kSampleStages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  const VkPipelineStageFlags to_dst_src_stage =
      !narrow_resolve_barriers_ ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
      : entry->current_layout == VK_IMAGE_LAYOUT_UNDEFINED
          ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
          : (kSampleStages | VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkImageMemoryBarrier to_dst{};
  to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_dst.srcAccessMask =
      entry->current_layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0u : VK_ACCESS_SHADER_READ_BIT;
  to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_dst.oldLayout = entry->current_layout;
  to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.image = entry->image;
  to_dst.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();

  if (mode == Mode::kDepthBufferCopy) {
    VkBufferMemoryBarrier scratch_to_read{};
    scratch_to_read.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    scratch_to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    scratch_to_read.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    scratch_to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    scratch_to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    scratch_to_read.buffer = scratch_buffer_;
    scratch_to_read.offset = 0;
    scratch_to_read.size = depth_copy_bytes;
    dfn.vkCmdPipelineBarrier(
        cmd,
        narrow_resolve_barriers_ ? (to_dst_src_stage | VK_PIPELINE_STAGE_TRANSFER_BIT)
                                 : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &scratch_to_read, 1, &to_dst);

    VkBufferImageCopy buf_to_img{};
    buf_to_img.bufferOffset = 0;
    buf_to_img.bufferRowLength = 0;
    buf_to_img.bufferImageHeight = 0;
    buf_to_img.imageSubresource = dst_layers;
    buf_to_img.imageOffset = {host_dst.x, host_dst.y, dst_z};
    buf_to_img.imageExtent = {host_dst.width, host_dst.height, 1};
    dfn.vkCmdCopyBufferToImage(cmd, scratch_buffer_, entry->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buf_to_img);
  } else {
    dfn.vkCmdPipelineBarrier(cmd, to_dst_src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &to_dst);

    switch (mode) {
      case Mode::kCopy: {
        VkImageCopy region{};
        region.srcSubresource = src_layers;
        region.srcOffset = {host_src.x, host_src.y, 0};
        region.dstSubresource = dst_layers;
        region.dstOffset = {host_dst.x, host_dst.y, dst_z};
        region.extent = {host_src.width, host_src.height, 1};
        ExtraVk().vkCmdCopyImage(cmd, req.src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 entry->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        break;
      }
      case Mode::kResolve: {
        VkImageResolve region{};
        region.srcSubresource = src_layers;
        region.srcOffset = {host_src.x, host_src.y, 0};
        region.dstSubresource = dst_layers;
        region.dstOffset = {host_dst.x, host_dst.y, dst_z};
        region.extent = {host_src.width, host_src.height, 1};
        ExtraVk().vkCmdResolveImage(cmd, req.src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    entry->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        break;
      }
      case Mode::kBlit: {
        VkImageBlit region{};
        region.srcSubresource = src_layers;
        region.srcOffsets[0] = {host_src.x, host_src.y, 0};
        region.srcOffsets[1] = {host_src.x + int32_t(host_src.width),
                                host_src.y + int32_t(host_src.height), 1};
        region.dstSubresource = dst_layers;
        region.dstOffsets[0] = {host_dst.x, host_dst.y, dst_z};
        region.dstOffsets[1] = {host_dst.x + int32_t(host_dst.width),
                                host_dst.y + int32_t(host_dst.height), dst_z + 1};
        ExtraVk().vkCmdBlitImage(cmd, req.src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 entry->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                                 blit_filter);
        break;
      }
      default:
        break;
    }
  }

  VkImageMemoryBarrier to_read = to_dst;
  to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  dfn.vkCmdPipelineBarrier(
      cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
      narrow_resolve_barriers_ ? kSampleStages : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
      0, nullptr, 1, &to_read);
  entry->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  entry->gpu_resident = true;
  entry->resolved_rb_swapped =
      src_is_color && ((req.fetch.swizzle & 7u) == 2u && ((req.fetch.swizzle >> 6) & 7u) == 0u);
  entry->uploaded = true;
  entry->invalidated = false;
  entry->last_usage_submission = submission;
  ++resolve_copies_;
  return true;
}

namespace {

// Decodes a readback of the host formats used by color/depth resolve destinations into float
// RGBA (missing channels are 0, alpha 1). Returns false for unsupported formats.
bool DecodeReadbackToFloat4(VkFormat format, size_t pixel_count, const uint8_t* src,
                            size_t src_bytes, std::vector<float>& out) {
  out.assign(pixel_count * 4u, 0.0f);
  auto px = [&](size_t i, uint32_t c) -> float& { return out[i * 4u + c]; };
  for (size_t i = 0; i < pixel_count; ++i) {
    px(i, 3) = 1.0f;
    switch (format) {
      case VK_FORMAT_R8G8B8A8_UNORM:
        if (src_bytes < pixel_count * 4u) return false;
        for (uint32_t c = 0; c < 4; ++c) px(i, c) = src[i * 4u + c] / 255.0f;
        break;
      case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
        if (src_bytes < pixel_count * 4u) return false;
        const uint32_t v = ReadLe32(&src[i * 4u]);
        for (uint32_t c = 0; c < 3; ++c) px(i, c) = ((v >> (10 * c)) & 0x3FFu) / 1023.0f;
        px(i, 3) = (v >> 30) / 3.0f;
        break;
      }
      case VK_FORMAT_R8_UNORM:
        if (src_bytes < pixel_count) return false;
        px(i, 0) = src[i] / 255.0f;
        break;
      case VK_FORMAT_R8G8_UNORM:
        if (src_bytes < pixel_count * 2u) return false;
        for (uint32_t c = 0; c < 2; ++c) px(i, c) = src[i * 2u + c] / 255.0f;
        break;
      case VK_FORMAT_R16_SFLOAT:
        if (src_bytes < pixel_count * 2u) return false;
        px(i, 0) = IeeeHalfToFloat(ReadLe16(&src[i * 2u]));
        break;
      case VK_FORMAT_R16_UNORM:
        if (src_bytes < pixel_count * 2u) return false;
        px(i, 0) = ReadLe16(&src[i * 2u]) / 65535.0f;
        break;
      case VK_FORMAT_R16G16_SFLOAT:
        if (src_bytes < pixel_count * 4u) return false;
        for (uint32_t c = 0; c < 2; ++c) {
          px(i, c) = IeeeHalfToFloat(ReadLe16(&src[i * 4u + c * 2]));
        }
        break;
      case VK_FORMAT_R16G16B16A16_SFLOAT:
        if (src_bytes < pixel_count * 8u) return false;
        for (uint32_t c = 0; c < 4; ++c) {
          px(i, c) = IeeeHalfToFloat(ReadLe16(&src[i * 8u + c * 2]));
        }
        break;
      case VK_FORMAT_R16G16B16A16_SNORM:
        if (src_bytes < pixel_count * 8u) return false;
        for (uint32_t c = 0; c < 4; ++c) {
          px(i, c) = std::max(-1.0f, int16_t(ReadLe16(&src[i * 8u + c * 2])) / 32767.0f);
        }
        break;
      case VK_FORMAT_R32_SFLOAT:
        if (src_bytes < pixel_count * 4u) return false;
        px(i, 0) = std::bit_cast<float>(ReadLe32(&src[i * 4u]));
        break;
      case VK_FORMAT_R32G32_SFLOAT:
        if (src_bytes < pixel_count * 8u) return false;
        for (uint32_t c = 0; c < 2; ++c) {
          px(i, c) = std::bit_cast<float>(ReadLe32(&src[i * 8u + c * 4]));
        }
        break;
      case VK_FORMAT_R32G32B32A32_SFLOAT:
        if (src_bytes < pixel_count * 16u) return false;
        for (uint32_t c = 0; c < 4; ++c) {
          px(i, c) = std::bit_cast<float>(ReadLe32(&src[i * 16u + c * 4]));
        }
        break;
      default:
        return false;
    }
  }
  return true;
}

}  // namespace

bool TextureManager::DumpResolvedTexture(const xenos::xe_gpu_texture_fetch_t& fetch,
                                         uint32_t level, uint32_t slice,
                                         const std::filesystem::path& dir,
                                         const std::string& name) {
  TextureKey key;
  uint8_t signs = 0;
  if (!initialized_ || !BuildTextureKey(fetch, key, signs)) {
    return false;
  }
  auto it = textures_.find(key);
  if (it == textures_.end()) {
    return false;
  }
  TextureEntry& entry = it->second;
  if (!entry.supports_transfer_src || entry.image == VK_NULL_HANDLE || level > key.mip_max_level) {
    return false;
  }
  const RtScale scale = GetResolvedTextureScale(key);
  const uint32_t w = std::max((key.GetWidth() * scale.x) >> level, 1u);
  const uint32_t h = std::max((key.GetHeight() * scale.y) >> level, 1u);
  const bool is_3d = key.dimension == xenos::DataDimension::k3D;
  size_t copy_bytes = 0;
  if (!ReadbackEntryLevel(entry, level, is_3d ? 0u : slice, is_3d ? int32_t(slice) : 0, w, h,
                          copy_bytes)) {
    return false;
  }
  const auto* raw = static_cast<const uint8_t*>(readback_mapped_);
  const size_t pixel_count = size_t(w) * size_t(h);
  std::vector<float> rgba_f;
  if (!DecodeReadbackToFloat4(entry.image_format, pixel_count, raw, copy_bytes, rgba_f)) {
    REXLOG_INFO("resolve-dump {}: unsupported host format {}", name, int(entry.image_format));
    return false;
  }
  float mn[4], mx[4];
  double sum[4] = {};
  for (uint32_t c = 0; c < 4; ++c) {
    mn[c] = INFINITY;
    mx[c] = -INFINITY;
  }
  std::vector<uint8_t> rgba8(pixel_count * 4u);
  for (size_t i = 0; i < pixel_count; ++i) {
    for (uint32_t c = 0; c < 4; ++c) {
      const float v = rgba_f[i * 4u + c];
      mn[c] = std::min(mn[c], v);
      mx[c] = std::max(mx[c], v);
      sum[c] += v;
      rgba8[i * 4u + c] = FloatToU8(c == 3 ? 1.0f : v);
    }
  }
  const double inv = 1.0 / double(pixel_count);
  const char* fmt_name = FormatInfo::Get(key.format)->name;
  REXLOG_INFO(
      "resolve-dump {} fmt={} host={} {}x{} level={} slice={} min=({:.4f},{:.4f},{:.4f},{:.4f}) "
      "max=({:.4f},{:.4f},{:.4f},{:.4f}) mean=({:.4f},{:.4f},{:.4f},{:.4f})",
      name, fmt_name, int(entry.image_format), w, h, level, slice, mn[0], mn[1], mn[2], mn[3],
      mx[0], mx[1], mx[2], mx[3], sum[0] * inv, sum[1] * inv, sum[2] * inv, sum[3] * inv);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  char fname[256];
  std::snprintf(fname, sizeof(fname), "%s_%s_%ux%u_l%u.png", name.c_str(),
                SanitizeFilenameToken(fmt_name).c_str(), w, h, level);
  return WriteRgba8Png(dir / fname, w, h, rgba8.data());
}

void TextureManager::LogResolveSummary() const {
  REXLOG_INFO("  resolve copies={} resolve failures={}", resolve_copies_, resolve_failures_);
  if (resolve_failures_ == 0) {
    return;
  }
  for (size_t i = 0; i < resolve_failures_by_reason_.size(); ++i) {
    if (resolve_failures_by_reason_[i] > 0) {
      REXLOG_INFO("    failure reason {}: {}",
                  ResolveFailureReasonName(ResolveFailureReason(i)),
                  resolve_failures_by_reason_[i]);
    }
  }
  std::vector<std::pair<ResolveFailureKey, uint64_t>> sorted(resolve_failure_signatures_.begin(),
                                                             resolve_failure_signatures_.end());
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
    if (a.second != b.second) {
      return a.second > b.second;
    }
    return std::memcmp(&a.first, &b.first, sizeof(a.first)) < 0;
  });
  for (const auto& [k, count] : sorted) {
    const FormatInfo* fmt_info = FormatInfo::Get(k.dst_guest_format & 0x3Fu);
    REXLOG_INFO(
        "    [{}x] reason={} src={}{} vk_fmt={} ({}x{}) -> dst={}({}) vk_fmt={} ({}x{} level {})",
        count, ResolveFailureReasonName(ResolveFailureReason(k.reason)),
        k.src_is_depth ? "DS" : "RT", k.src_multisampled ? " (MSAA)" : "", k.src_vk_format,
        k.src_width, k.src_height, fmt_info ? fmt_info->name : "unknown", k.dst_guest_format,
        k.dst_vk_format, k.dst_width, k.dst_height, k.level);
  }
}

void TextureManager::LogSummary() const {
  std::lock_guard stats_lock(stats_mutex_);
  if (total_resolve_calls_ == 0 && !dump_enabled_) {
    return;
  }
  REXLOG_INFO(
      "TextureManager summary: resolve_calls={}, cache_hits={} (fast_path={}), "
      "hash_reuploads={}, identical_skips={}, invalid_fetch={}, unbound_fetch={}, "
      "upload_failures={}",
      total_resolve_calls_, total_cache_hits_, total_fast_hits_, total_reuploads_hash_changed_,
      total_identical_skips_, total_invalid_fetch_, total_unbound_fetch_,
      total_upload_failures_);
  if (REXCVAR_GET(ssx_native_texture_fetch_diag)) {
    REXLOG_INFO(
        "TexFetchDiag: reasons not_texture={} invalid_1d={} invalid_3d={} invalid_cube={} "
        "unknown_format={} no_pages={} zero_pitch={} extent_too_large={} distinct_samples={} "
        "dropped_samples={}",
        fetch_reject_reasons_[size_t(FetchRejectReason::kNotTexture)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kInvalid1D)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kInvalid3D)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kInvalidCube)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kUnknownFormat)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kNoPages)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kZeroPitch)],
        fetch_reject_reasons_[size_t(FetchRejectReason::kExtentTooLarge)],
        fetch_diag_samples_.size(), fetch_diag_dropped_);
    for (const FetchDiagSample& sample : fetch_diag_samples_) {
      const FormatInfo* fmt_info = FormatInfo::Get(sample.format);
      REXLOG_INFO(
          "TexFetchDiag: [{}x] reason={} type={} dim={} fmt={}({}) {}x{}x{} base_page={:#07X} "
          "mip_page={:#07X} pitch={} mip_levels={}..{} tiled={} packed_mips={} stacked={} "
          "endian={} stage={} slot={} vs={:016X} ps={:016X} dwords={:08X} {:08X} {:08X} "
          "{:08X} {:08X} {:08X}",
          sample.count, FetchRejectReasonName(sample.reason), uint32_t(sample.type),
          uint32_t(sample.dimension), uint32_t(sample.format),
          fmt_info ? fmt_info->name : "unknown", sample.width, sample.height, sample.depth,
          sample.base_page, sample.mip_page, sample.pitch, sample.mip_min_level,
          sample.mip_max_level, uint32_t(sample.tiled), uint32_t(sample.packed_mips),
          uint32_t(sample.stacked), uint32_t(sample.endianness), uint32_t(sample.stage),
          uint32_t(sample.slot), sample.vs_hash, sample.ps_hash, sample.dwords[0],
          sample.dwords[1], sample.dwords[2], sample.dwords[3], sample.dwords[4],
          sample.dwords[5]);
    }
  }
  for (uint32_t i = 0; i < 64u; ++i) {
    if (distinct_by_format_[i] == 0 && uploads_by_format_[i] == 0) {
      continue;
    }
    const FormatInfo* info = FormatInfo::Get(i);
    REXLOG_INFO("  format {} ({}): distinct={}, uploads={}", info ? info->name : "unknown", i,
                distinct_by_format_[i], uploads_by_format_[i]);
  }
  if (dump_enabled_) {
    REXLOG_INFO(
        "TextureManager dump summary: dir='{}', dumped_pngs={}, skipped_all_zero={}, "
        "readback_failures={}",
        dump_dir_.string(), dumped_png_count_, dump_skipped_all_zero_, dump_readback_failures_);
  }
}

}  // namespace ssx::native
