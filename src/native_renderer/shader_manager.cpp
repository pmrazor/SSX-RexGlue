// ssx - Native Vulkan shader manager: guest shader/vdecl registry,
// host XDK vertex-fetch & interpolator patching, and SpirvShaderTranslator cache.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "native_renderer/shader_manager.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include <xxh3.h>

#include <rex/cvar.h>

#include <rex/graphics/format/ucode.h>
#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/string/buffer.h>

#include "native_renderer/perf_stats.h"
#include "native_renderer/pipeline_cache.h"
#include "native_renderer/shader_storage.h"

REXCVAR_DEFINE_STRING(
    ssx_native_spirv_dump, "", "SSX",
    "Diagnostic: directory to write every guest shader translation the native renderer uses "
    "(translated or taken from the pre-warm) as <vs|ps>_<ucode hash>_<modification>.spv plus "
    "the guest ucode disassembly (<vs|ps>_<ucode hash>.ucode.txt). Empty = off.");
// Defined in native_renderer.cpp.
REXCVAR_DECLARE(bool, ssx_native_debug_null_ps);

namespace ssx::native {

namespace {

constexpr size_t kMaxRecordedShaderTestFailures = 16;
constexpr uint64_t kMaxDumpedInvalidShaders = 16;
constexpr size_t kMaxRecordedPatchMismatches = 16;

// Verified in tools/default_image.bin at 0x82286038 (64 entries).
constexpr std::array<uint8_t, 64> kVertexFormatDwords = {{
    0, 0, 0, 0, 0, 0, 1, 1,  // 0..7   (6=k_8_8_8_8, 7=k_2_10_10_10)
    0, 0, 0, 0, 0, 0, 0, 0,  // 8..15
    1, 1, 0, 0, 0, 0, 0, 0,  // 16..23 (16=k_10_11_11, 17=k_11_11_10)
    0, 1, 2, 0, 0, 0, 0, 1,  // 24..31 (25=k_16_16, 26=k_16_16_16_16, 31=k_16_16_FLOAT)
    2, 1, 2, 4, 1, 2, 4, 0,  // 32..39 (32=16x4F, 33=32, 34=32x2, 35=32x4, 36..38=32F)
    0, 0, 0, 0, 0, 0, 0, 0,  // 40..47
    0, 0, 0, 0, 0, 0, 0, 0,  // 48..55
    0, 3, 0, 0, 0, 0, 0, 0,  // 56..63 (57=k_32_32_32_FLOAT)
}};

inline bool IsPlausibleGuestAddr(uint32_t addr) noexcept { return addr >= 0x10000u; }

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

inline uint16_t LoadGuestU16(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint16_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

inline uint8_t LoadGuestU8(uint8_t* base, uint32_t addr) noexcept {
  return *rex::memory::GuestPtr<const uint8_t*>(base, addr);
}

inline uint32_t ReadBE32(const uint8_t* p) noexcept {
  uint32_t v;
  std::memcpy(&v, p, sizeof(v));
  return rex::byte_swap(v);
}

inline uint16_t ReadBE16(const uint8_t* p) noexcept {
  uint16_t v;
  std::memcpy(&v, p, sizeof(v));
  return rex::byte_swap(v);
}

uint64_t HashUcodeBytes(const uint8_t* ptr, uint32_t size) noexcept {
  return XXH3_64bits(ptr, size);
}

bool IsKnownFetchOpcode(rex::graphics::ucode::FetchOpcode opcode) noexcept {
  using rex::graphics::ucode::FetchOpcode;
  switch (opcode) {
    case FetchOpcode::kVertexFetch:
    case FetchOpcode::kTextureFetch:
    case FetchOpcode::kGetTextureBorderColorFrac:
    case FetchOpcode::kGetTextureComputedLod:
    case FetchOpcode::kGetTextureGradients:
    case FetchOpcode::kGetTextureWeights:
    case FetchOpcode::kSetTextureLod:
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      return true;
    default:
      return false;
  }
}

// --ssx_native_spirv_dump: write the SPIR-V of a shader translation (and its ucode
// disassembly) the first time a draw uses it. Called with the ShaderManager mutex held.
void DumpSpirvTranslation(const rex::graphics::SpirvShader& shader, uint64_t mod_value,
                          std::span<const uint32_t> words) {
  const std::string& dir = REXCVAR_GET(ssx_native_spirv_dump);
  if (dir.empty() || words.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const char* stage = shader.type() == rex::graphics::xenos::ShaderType::kPixel ? "ps" : "vs";
  char name[96];
  std::snprintf(name, sizeof(name), "%s_%016llX_%016llX.spv", stage,
                static_cast<unsigned long long>(shader.ucode_data_hash()),
                static_cast<unsigned long long>(mod_value));
  std::filesystem::path path = std::filesystem::path(dir) / name;
  if (std::ofstream f(path, std::ios::binary | std::ios::trunc); f) {
    f.write(reinterpret_cast<const char*>(words.data()),
            std::streamsize(words.size_bytes()));
  }
  std::snprintf(name, sizeof(name), "%s_%016llX.ucode.txt", stage,
                static_cast<unsigned long long>(shader.ucode_data_hash()));
  path = std::filesystem::path(dir) / name;
  if (!shader.ucode_disassembly().empty() && !std::filesystem::exists(path, ec)) {
    if (std::ofstream f(path, std::ios::binary | std::ios::trunc); f) {
      f << shader.ucode_disassembly();
    }
  }
}

// Reimplementation of sub_8233F520 constant-table parser on a cached container blob + pPhys.
std::vector<LiteralConstantSpan> ParseSection1LiteralConstants(std::span<const uint8_t> container,
                                                               uint8_t* base, uint32_t phys_addr,
                                                               uint32_t phys_size) {
  std::vector<LiteralConstantSpan> out;
  if (container.size() < 24 || !base || !IsPlausibleGuestAddr(phys_addr)) {
    return out;
  }
  const uint32_t ct_off = ReadBE32(container.data() + 20);
  if (ct_off == 0 || uint64_t(ct_off) + 20u > container.size()) {
    return out;
  }
  const uint8_t* ct = container.data() + ct_off;
  const uint32_t sec1_bytes = ReadBE32(ct + 16);
  const uint32_t entries_begin = ct_off + 20u;
  const uint64_t entries_end =
      std::min<uint64_t>(uint64_t(entries_begin) + sec1_bytes, container.size());
  for (uint64_t pos = entries_begin; pos + 8u <= entries_end; pos += 8u) {
    const uint8_t* ent = container.data() + pos;
    const uint16_t start_vec4_reg = ReadBE16(ent + 0);
    const uint16_t dword_count = ReadBE16(ent + 2);
    const uint32_t phys_byte_off = ReadBE32(ent + 4);
    if (dword_count == 0u) {
      break;
    }
    if (uint64_t(phys_byte_off) + uint64_t(dword_count) * 4u > phys_size) {
      break;
    }
    LiteralConstantSpan span;
    span.start_vec4_reg = start_vec4_reg;
    span.values.resize(dword_count);
    const auto* src =
        rex::memory::GuestPtr<const uint32_t*>(base, phys_addr + phys_byte_off);
    for (uint16_t i = 0; i < dword_count; ++i) {
      const uint32_t bits = rex::memory::load_and_swap<uint32_t>(&src[i]);
      span.values[i] = std::bit_cast<float>(bits);
    }
    out.push_back(std::move(span));
  }
  return out;
}

// Reimplements sub_8233EAD0's Phase-1 swizzle LUT (0x82285810) and composition.
//
// In matched mode, decl_swiz_4lanes packs (sx<<13)|(sy<<10)|(sz<<7)|(sw<<4) with
// 8in16 XOR already applied; in unmatched mode, sub_8233EAD0 uses 0x9250 (0,0,0,1).
// LUT entries for orig_lane 4..7 produce: 4->4(k0), 5->5(k1), 6->4(k0), 7->7(kKeep).
uint32_t ComposeVFetchDstSwizzle(uint32_t orig_w1, uint16_t decl_swiz_4lanes) noexcept {
  uint32_t out_swiz = 0;
  for (uint32_t lane = 0; lane < 4; ++lane) {
    const uint32_t orig_sel = (orig_w1 >> (3u * lane)) & 7u;
    uint32_t mapped;
    if (orig_sel < 4u) {
      mapped = (decl_swiz_4lanes >> (13u - 3u * orig_sel)) & 7u;
    } else if (orig_sel == 5u) {
      mapped = 5u;
    } else if (orig_sel == 7u) {
      mapped = 7u;
    } else {
      mapped = 4u;  // orig_sel == 4 or 6 both read 0x0008 from 0x82285810 -> k0 (4)
    }
    out_swiz |= (mapped << (3u * lane));
  }
  return out_swiz & 0xFFFu;
}

uint16_t BuildMatchedDeclSwiz4Lanes(uint32_t elem_type) noexcept {
  uint32_t sx = (elem_type >> 10) & 7u;
  uint32_t sy = (elem_type >> 13) & 7u;
  uint32_t sz = (elem_type >> 16) & 7u;
  uint32_t sw = (elem_type >> 19) & 7u;
  if ((elem_type & 0xC0u) == 0x40u) {
    if (sx <= 3u) sx ^= 1u;
    if (sy <= 3u) sy ^= 1u;
    if (sz <= 3u) sz ^= 1u;
    if (sw <= 3u) sw ^= 1u;
  }
  return uint16_t((sx << 13) | (sy << 10) | (sz << 7) | (sw << 4));
}

// Phase-2 StreamKey from sub_8233EAD0: (const_index << 2) | const_index_sel.
// Note: this differs from (w0 >> 20) & 0x7F because const_index is [24:20] and
// const_index_sel is [26:25]; (const_index << 2) | const_index_sel equals vf = 95 - stream.
inline uint32_t ExtractStreamKey(uint32_t w0) noexcept {
  return ((w0 >> 18) & 0x7Cu) | ((w0 >> 25) & 0x3u);
}

inline int32_t SignExtend23(uint32_t v) noexcept {
  v &= 0x7FFFFFu;
  return (v & 0x400000u) ? static_cast<int32_t>(v | 0xFF800000u) : static_cast<int32_t>(v);
}

// Reimplements sub_8233F0F8: overwrites export ALU instructions listed for a stripped
// interpolator with the 96-bit ALU NOP {0xC8000000, 0x00000000, 0x02000000}.
void ApplyStripInterpolator(const GuestVertexShader& vs, const GuestVsSlot& slot,
                            uint32_t export_entry, std::vector<uint32_t>& ucode_words) noexcept {
  const uint32_t vs_out_count = (slot.interp_hdr20 >> 5) & 0x1Fu;
  const uint32_t list_start_idx = (export_entry >> 16) & 0xFFFu;
  const uint32_t byte_base =
      slot.sub_offset + (slot.n_pre + slot.n_vf + 9u + vs_out_count + list_start_idx) * 4u;
  const size_t instr_count = ucode_words.size() / 3u;
  for (uint64_t pos = byte_base; pos + 4u <= vs.container_bytes.size(); pos += 4u) {
    const uint32_t item = ReadBE32(vs.container_bytes.data() + pos);
    const uint32_t alu_idx = item & 0xFFFu;
    if (alu_idx < instr_count) {
      ucode_words[alu_idx * 3u + 0] = 0xC8000000u;
      ucode_words[alu_idx * 3u + 1] = 0x00000000u;
      ucode_words[alu_idx * 3u + 2] = 0x02000000u;
    }
    if ((item & 0x1000u) != 0u) {
      break;
    }
  }
}

// Reimplements sub_8233F1C8: remaps export ALU vector_dest[3:0] to match PS input slot.
void ApplyRemapInterpolator(const GuestVertexShader& vs, const GuestVsSlot& slot,
                            uint32_t export_entry, uint32_t ps_entry,
                            std::vector<uint32_t>& ucode_words) noexcept {
  const uint32_t vs_out_count = (slot.interp_hdr20 >> 5) & 0x1Fu;
  const uint32_t list_start_idx = (export_entry >> 16) & 0xFFFu;
  const uint32_t byte_base =
      slot.sub_offset + (slot.n_pre + slot.n_vf + 9u + vs_out_count + list_start_idx) * 4u;
  const uint32_t new_dest = (ps_entry >> 8) & 0xFu;
  const size_t instr_count = ucode_words.size() / 3u;
  for (uint64_t pos = byte_base; pos + 4u <= vs.container_bytes.size(); pos += 4u) {
    const uint32_t item = ReadBE32(vs.container_bytes.data() + pos);
    const uint32_t alu_idx = item & 0xFFFu;
    if (alu_idx < instr_count) {
      ucode_words[alu_idx * 3u + 0] = (ucode_words[alu_idx * 3u + 0] & ~0xFu) | new_dest;
    }
    if ((item & 0x1000u) != 0u) {
      break;
    }
  }
}

// Reimplements sub_8233F280: strips unused VS interpolator exports and remaps kept
// export vector_dest slots to match PS input registers; updates SQ_PROGRAM_CNTL::vs_export_count.
bool PatchVsInterpolators(const GuestVertexShader& vs, const GuestVsSlot& slot,
                          const GuestPixelShader* ps, std::vector<uint32_t>& ucode_words,
                          uint32_t& io_sq_program_cntl) noexcept {
  if ((slot.interp_hdr20 & 0x40000u) != 0u) {
    return false;
  }
  if (ps && (ps->interp_hdr20 & 0x20000u) != 0u) {
    return false;
  }

  const uint32_t vs_out_count = (slot.interp_hdr20 >> 5) & 0x1Fu;
  const uint32_t exp_tbl_off = slot.sub_offset + (slot.n_pre + slot.n_vf + 9u) * 4u;
  auto read_vs_export = [&](uint32_t idx) -> uint32_t {
    const uint64_t off = uint64_t(exp_tbl_off) + uint64_t(idx) * 4u;
    if (off + 4u <= vs.container_bytes.size()) {
      return ReadBE32(vs.container_bytes.data() + off);
    }
    return 0u;
  };

  uint32_t ps_in_count = 0;
  uint32_t ps_export_max = 0;
  if (ps) {
    ps_in_count = std::min<uint32_t>((ps->interp_hdr20 >> 5) & 0x1Fu,
                                     uint32_t(ps->ps_in_table.size()));
    ps_export_max = ps->interp_hdr20 & 0x1Fu;
    if (ps_export_max != 0u) {
      ps_export_max -= 1u;
    }
  }

  uint32_t vs_idx = 0;
  for (uint32_t p = 0; p < ps_in_count; ++p) {
    const uint32_t ps_ent = ps->ps_in_table[p];
    const uint8_t ps_sem = uint8_t(ps_ent & 0xFFu);
    while (vs_idx < vs_out_count) {
      const uint32_t vs_ent = read_vs_export(vs_idx);
      if (uint8_t(vs_ent & 0xFFu) >= ps_sem) {
        break;
      }
      ApplyStripInterpolator(vs, slot, vs_ent, ucode_words);
      ++vs_idx;
    }
    const uint32_t vs_ent = read_vs_export(vs_idx);
    if (((vs_ent ^ ps_ent) & 0xF00u) != 0u) {
      ApplyRemapInterpolator(vs, slot, vs_ent, ps_ent, ucode_words);
    }
    ++vs_idx;
  }

  while (vs_idx < vs_out_count) {
    const uint32_t vs_ent = read_vs_export(vs_idx);
    ApplyStripInterpolator(vs, slot, vs_ent, ucode_words);
    ++vs_idx;
  }

  io_sq_program_cntl =
      (io_sq_program_cntl & 0xFF0FFFFFu) | ((ps_export_max & 0xFu) << 20);
  return true;
}

const GuestVertexElem* FindMatchingDeclElem(const GuestVertexDeclaration* vdecl,
                                            uint8_t want_usage, uint8_t want_idx) noexcept {
  if (!vdecl) {
    return nullptr;
  }
  for (const GuestVertexElem& e : vdecl->elements) {
    if (e.usage == want_usage && e.usage_index == want_idx) {
      return &e;
    }
  }
  return nullptr;
}

// Exact 3-phase reimplementation of sub_8233EAD0 on host-endian ucode_words.
void PatchVsVFetch(const GuestVsSlot& slot, const GuestVertexDeclaration* vdecl,
                   const std::array<uint8_t, 16>& strides,
                   std::vector<uint32_t>& ucode_words) {
  const uint32_t n_vf = slot.n_vf;
  if (n_vf == 0u || slot.patch_table.size() < n_vf || slot.saved_vfetch.size() < n_vf) {
    return;
  }

  std::vector<std::array<uint32_t, 3>> buf(n_vf);

  // Phase 1: Match elements & rewrite Dword 0/1/2 into buf[].
  for (uint32_t i = 0; i < n_vf; ++i) {
    uint32_t w0 = slot.saved_vfetch[i][0];
    uint32_t w1 = slot.saved_vfetch[i][1];
    uint32_t w2 = slot.saved_vfetch[i][2];
    const uint32_t entry = slot.patch_table[i];
    const uint8_t want_usage = uint8_t((entry >> 12) & 0xFu);
    const uint8_t want_idx = uint8_t((entry >> 16) & 0xFu);

    const GuestVertexElem* elem = FindMatchingDeclElem(vdecl, want_usage, want_idx);
    if (elem && elem->stream < 16u) {
      const uint32_t vf = 95u - uint32_t(elem->stream);
      const uint32_t encoded_vf = ((vf / 3u) & 0x1Fu) | ((vf % 3u) << 5);
      w0 = (w0 & ~0x3FF00000u) | (encoded_vf << 20);
      const uint16_t decl_swiz = BuildMatchedDeclSwiz4Lanes(elem->type);
      const uint32_t sw = ComposeVFetchDstSwizzle(w1, decl_swiz);
      w1 = (w1 & 0xBFC0C000u) | ((elem->type & 0x3Fu) << 16) | ((elem->type & 0x300u) << 4) | sw;
      w2 = (w2 & 0x80000000u) | ((uint32_t(elem->offset) << 6) & 0x7FFFFF00u) |
           uint32_t(strides[elem->stream]);
    } else {
      w0 = (w0 & ~0x3FF00000u) | (95u << 20);
      const uint32_t sw = ComposeVFetchDstSwizzle(w1, 0x9250u);
      w1 = (w1 & 0xBFC6C000u) | 0x00060000u | sw;
      w2 = (w2 & 0x80000000u) | uint32_t(strides[0]);
    }
    buf[i] = {w0, w1, w2};
  }

  // Phase 2: Reorder groups with exchange sort & coalesce mini-fetches.
  for (uint32_t i = 0; i < n_vf;) {
    while (i < n_vf && (slot.patch_table[i] & 0x300000u) == 0u) {
      ++i;
    }
    if (i >= n_vf) {
      break;
    }
    const uint32_t start = i;
    uint32_t end = start + 1u;
    while (end < n_vf && (slot.patch_table[end] & 0x300000u) == 0u) {
      ++end;
    }
    if (end >= n_vf) {
      break;
    }
    i = end + 1u;

    int32_t pinned_key = -1;
    uint32_t sort_end = end + 1u;
    if ((slot.patch_table[end] & 0x300000u) == 0x300000u) {
      pinned_key = static_cast<int32_t>(ExtractStreamKey(buf[end][0]));
      sort_end = end;
    }

    // Exact exchange sort matching sub_8233EAD0 lines 618-744 (note: non-adjacent swaps
    // differ from adjacent bubble sort when keys tie).
    for (uint32_t a = start; a + 1u < sort_end; ++a) {
      for (uint32_t b = a + 1u; b < sort_end; ++b) {
        const int32_t key_a = static_cast<int32_t>(ExtractStreamKey(buf[a][0]));
        const int32_t key_b = static_cast<int32_t>(ExtractStreamKey(buf[b][0]));
        int32_t cmp = key_b - key_a;
        bool do_swap = false;
        if (cmp != 0) {
          if (key_a == pinned_key) {
            do_swap = true;
          } else if (key_b == pinned_key) {
            do_swap = false;
          } else {
            do_swap = (cmp > 0);
          }
        } else {
          const int32_t off_a = SignExtend23((buf[a][2] >> 8) & 0x7FFFFFu);
          const int32_t off_b = SignExtend23((buf[b][2] >> 8) & 0x7FFFFFu);
          cmp = off_a - off_b;
          if (cmp == 0) {
            const uint32_t dw_a = kVertexFormatDwords[(buf[a][1] >> 16) & 0x3Fu];
            const uint32_t dw_b = kVertexFormatDwords[(buf[b][1] >> 16) & 0x3Fu];
            cmp = static_cast<int32_t>(dw_a) - static_cast<int32_t>(dw_b);
          }
          do_swap = (cmp > 0);
        }
        if (do_swap) {
          std::swap(buf[a], buf[b]);
        }
      }
    }

    uint32_t anchor = start;
    for (uint32_t cur = start + 1u; cur <= end; ++cur) {
      if (ExtractStreamKey(buf[cur][0]) != ExtractStreamKey(buf[anchor][0])) {
        anchor = cur;
        continue;
      }
      const uint32_t off_anchor = static_cast<uint32_t>(SignExtend23((buf[anchor][2] >> 8) & 0x7FFFFFu));
      const uint32_t off_cur = static_cast<uint32_t>(SignExtend23((buf[cur][2] >> 8) & 0x7FFFFFu));
      if (off_anchor > off_cur) {
        anchor = cur;
        continue;
      }
      const uint32_t dw_cur = kVertexFormatDwords[(buf[cur][1] >> 16) & 0x3Fu];
      const uint32_t span = (off_cur - off_anchor) + dw_cur;
      if (span > 8u) {
        anchor = cur;
        continue;
      }
      const uint32_t cur_pref = (buf[anchor][0] >> 27) & 7u;
      const uint32_t wanted_pref = span - 1u;
      const uint32_t new_pref = (cur_pref <= wanted_pref) ? wanted_pref : cur_pref;
      buf[anchor][0] = (buf[anchor][0] & ~0x38000000u) | ((new_pref & 7u) << 27);
      buf[cur][1] |= 0x40000000u;
    }
  }

  // Phase 3: Write patched 12-byte instructions back into ucode_words.
  const size_t total_slots = ucode_words.size() / 3u;
  for (uint32_t i = 0; i < n_vf; ++i) {
    const uint32_t idx = slot.patch_table[i] & 0xFFFu;
    if (idx < total_slots) {
      ucode_words[idx * 3u + 0] = buf[i][0];
      ucode_words[idx * 3u + 1] = buf[i][1];
      ucode_words[idx * 3u + 2] = buf[i][2];
    }
  }
}

inline uint64_t Mix64(uint64_t x) noexcept {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  x ^= x >> 31;
  return x;
}

struct ShaderExitGuard {
  ~ShaderExitGuard() { ShaderManager::Get().LogPatchTestSummary(); }
} g_shader_exit_guard;

}  // namespace

ShaderManager& ShaderManager::Get() {
  static ShaderManager instance;
  return instance;
}

size_t ShaderManager::NativeVsVariantKeyHash::operator()(
    const NativeVsVariantKey& k) const noexcept {
  return static_cast<size_t>(XXH3_64bits(&k, sizeof(k)));
}

size_t ShaderManager::ShaderCacheKeyHash::operator()(const ShaderCacheKey& k) const noexcept {
  const uint64_t meta =
      uint64_t(k.type) | (uint64_t(k.scale_x) << 8) | (uint64_t(k.scale_y) << 16);
  return static_cast<size_t>(Mix64(k.ucode_hash ^ (meta * 0x9E3779B97F4A7C15ull)));
}

std::string ShaderManager::ValidateUcodeForAnalysis(std::span<const uint32_t> words) {
  using namespace rex::graphics::ucode;
  if (words.size() < 3) {
    return "ucode shorter than one control flow pair (" + std::to_string(words.size()) +
           " dwords)";
  }
  const uint32_t instr_slots = uint32_t(words.size() / 3);
  uint32_t cf_pair_bound = instr_slots;
  for (uint32_t i = 0; i < cf_pair_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(words.data() + i * 3, cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      if (IsControlFlowOpcodeExec(cf_ab[j].opcode())) {
        cf_pair_bound = std::min(cf_pair_bound, cf_ab[j].exec.address());
      }
    }
  }
  for (uint32_t i = 0; i < cf_pair_bound; ++i) {
    ControlFlowInstruction cf_ab[2];
    UnpackControlFlowInstructions(words.data() + i * 3, cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      const ControlFlowInstruction& cf = cf_ab[j];
      if (!IsControlFlowOpcodeExec(cf.opcode())) {
        continue;
      }
      const uint32_t address = cf.exec.address();
      const uint32_t count = cf.exec.count();
      if (uint64_t(address) + count > instr_slots) {
        return "CF " + std::to_string(i) + "." + std::to_string(j) + " exec range [" +
               std::to_string(address) + ", +" + std::to_string(count) +
               ") exceeds ucode (" + std::to_string(instr_slots) + " instruction slots)";
      }
      uint32_t sequence = cf.exec.sequence();
      for (uint32_t k = 0; k < count; ++k, sequence >>= 2) {
        if (!(sequence & 0b01)) {
          continue;
        }
        const auto& fetch =
            *reinterpret_cast<const FetchInstruction*>(words.data() + (address + k) * 3);
        if (!IsKnownFetchOpcode(fetch.opcode())) {
          return "CF " + std::to_string(i) + "." + std::to_string(j) +
                 " unknown fetch opcode " + std::to_string(uint32_t(fetch.opcode())) +
                 " at instruction " + std::to_string(address + k);
        }
      }
    }
  }
  return {};
}

void ShaderManager::EnsureTranslatorLocked() {
  if (translator_1x_) {
    return;
  }
  rex::graphics::SpirvShaderTranslator::Features features =
      vulkan_device_ ? rex::graphics::SpirvShaderTranslator::Features(vulkan_device_)
                     : rex::graphics::SpirvShaderTranslator::Features(false);
  // Keep a dedicated 1x translator for unscaled utility/shadow draws alongside the scaled one.
  translator_1x_ = std::make_unique<rex::graphics::SpirvShaderTranslator>(
      features, /*native_2x_msaa_with_attachments=*/false,
      /*native_2x_msaa_no_attachments=*/false, /*edram_fragment_shader_interlock=*/false, 1u, 1u);
  if (scale_x_ > 1u || scale_y_ > 1u) {
    translator_scaled_ = std::make_unique<rex::graphics::SpirvShaderTranslator>(
        features, /*native_2x_msaa_with_attachments=*/false,
        /*native_2x_msaa_no_attachments=*/false, /*edram_fragment_shader_interlock=*/false,
        scale_x_, scale_y_);
  } else {
    translator_scaled_.reset();
  }
  spirv_tools_ = std::make_unique<rex::ui::vulkan::SpirvToolsContext>();
  spirv_tools_ok_ = spirv_tools_->Initialize(features.spirv_version);
  if (!spirv_tools_ok_) {
    spirv_tools_.reset();
  }
}

rex::graphics::SpirvShaderTranslator& ShaderManager::GetTranslatorLocked(uint32_t scale_x,
                                                                          uint32_t scale_y) {
  EnsureTranslatorLocked();
  if ((scale_x > 1u || scale_y > 1u) && translator_scaled_) {
    return *translator_scaled_;
  }
  return *translator_1x_;
}

void ShaderManager::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device, uint32_t scale_x,
                               uint32_t scale_y) {
  std::lock_guard lock(mutex_);
  vulkan_device_ = vulkan_device;
  scale_x_ = scale_x ? scale_x : 1u;
  scale_y_ = scale_y ? scale_y : 1u;
  debug_null_ps_ = REXCVAR_GET(ssx_native_debug_null_ps);
  if (debug_null_ps_) {
    REXLOG_WARN("ShaderManager: --ssx_native_debug_null_ps: guest pixel shaders are replaced by "
                "the depth-only fragment shader");
  }
  // Re-create translators if device features weren't known yet or scale changed.
  translator_1x_.reset();
  translator_scaled_.reset();
  analyzed_shaders_.clear();
  depth_only_ps_spirv_.clear();
  if (spirv_tools_) {
    spirv_tools_->Shutdown();
    spirv_tools_.reset();
  }
  spirv_tools_ok_ = false;
  EnsureTranslatorLocked();
}

void ShaderManager::Shutdown() {
  std::lock_guard lock(mutex_);
  if (spirv_tools_) {
    spirv_tools_->Shutdown();
    spirv_tools_.reset();
  }
  spirv_tools_ok_ = false;
  translator_1x_.reset();
  translator_scaled_.reset();
  vulkan_device_ = nullptr;
  last_vs_variant_ = nullptr;
  vs_variants_.clear();
  analyzed_shaders_.clear();
  depth_only_ps_spirv_.clear();
  vs_by_addr_.clear();
  ps_by_addr_.clear();
  vdecl_by_addr_.clear();
  ps_interp_sig_ids_.clear();
}

uint32_t ShaderManager::InternPsInterpSignatureLocked(uint32_t interp_hdr20,
                                                      std::span<const uint32_t> ps_in_table) {
  std::string blob;
  blob.resize(4 + ps_in_table.size() * 4);
  const uint32_t masked_hdr = interp_hdr20 & 0x603FFu;
  std::memcpy(blob.data(), &masked_hdr, 4);
  for (size_t i = 0; i < ps_in_table.size(); ++i) {
    const uint32_t masked_ent = ps_in_table[i] & 0x0FFFu;
    std::memcpy(blob.data() + 4 + i * 4, &masked_ent, 4);
  }
  auto [it, inserted] = ps_interp_sig_ids_.emplace(std::move(blob), next_ps_interp_sig_id_);
  if (inserted) {
    ++next_ps_interp_sig_id_;
  }
  return it->second;
}

std::shared_ptr<GuestVertexShader> ShaderManager::GetOrRegisterVsLocked(uint8_t* base,
                                                                        uint32_t vs_addr,
                                                                        uint32_t func_addr_hint) {
  if (!base || !IsPlausibleGuestAddr(vs_addr)) {
    return nullptr;
  }
  if (auto it = vs_by_addr_.find(vs_addr); it != vs_by_addr_.end()) {
    return it->second;
  }

  // Reconstruct from guest D3DVertexShader layout (pVS + 872 = container, pVS + 32 = pPhys).
  const uint32_t container_addr = vs_addr + 872u;
  const uint32_t phys_addr = LoadGuestU32(base, vs_addr + 32u);
  const uint32_t flags = LoadGuestU32(base, container_addr + 0u);
  const uint32_t cached_size = LoadGuestU32(base, container_addr + 4u);
  const uint32_t physical_size = LoadGuestU32(base, container_addr + 8u);
  if (!IsPlausibleGuestAddr(phys_addr) || cached_size < 32u || cached_size > (1u << 20) ||
      physical_size == 0u || physical_size > (1u << 20)) {
    return nullptr;
  }

  auto vs = std::make_shared<GuestVertexShader>();
  vs->host_id = next_host_id_++;
  vs->guest_addr = vs_addr;
  vs->func_addr = func_addr_hint;
  vs->phys_addr = phys_addr;
  vs->flags = flags;
  vs->slot_count = (flags & 0x20u) ? 2u : 1u;
  vs->container_bytes.resize(cached_size);
  std::memcpy(vs->container_bytes.data(),
              rex::memory::GuestPtr<const uint8_t*>(base, container_addr), cached_size);

  for (uint32_t s = 0; s < vs->slot_count; ++s) {
    if (24u + s * 8u + 4u > cached_size) {
      break;
    }
    const uint32_t sub_off = ReadBE32(vs->container_bytes.data() + 24u + s * 8u);
    if (sub_off + 36u > cached_size) {
      continue;
    }
    const uint8_t* sub = vs->container_bytes.data() + sub_off;
    GuestVsSlot& slot = vs->slots[s];
    slot.sub_offset = sub_off;
    slot.ucode_byte_offset = ReadBE32(sub + 0u);
    slot.ucode_byte_size = ReadBE32(sub + 4u);
    slot.sq_program_cntl = ReadBE32(sub + 8u);
    slot.sq_context_misc = ReadBE32(sub + 12u);
    slot.interp_hdr20 = ReadBE32(sub + 20u);
    slot.n_pre = ReadBE32(sub + 24u);
    slot.n_vf = ReadBE32(sub + 28u);

    const uint64_t tbl_off = uint64_t(sub_off) + uint64_t(slot.n_pre + 9u) * 4u;
    if (slot.n_vf > 0u && tbl_off + uint64_t(slot.n_vf) * 4u <= cached_size) {
      slot.patch_table.resize(slot.n_vf);
      for (uint32_t i = 0; i < slot.n_vf; ++i) {
        slot.patch_table[i] = ReadBE32(vs->container_bytes.data() + tbl_off + i * 4u);
      }
    }

    if (uint64_t(slot.ucode_byte_offset) + slot.ucode_byte_size <= physical_size &&
        (slot.ucode_byte_size % 4u) == 0u && slot.ucode_byte_size > 0u) {
      const uint32_t ucode_dwords = slot.ucode_byte_size / 4u;
      slot.unpatched_ucode_be.resize(ucode_dwords);
      slot.unpatched_ucode_words.resize(ucode_dwords);
      const auto* guest_ucode =
          rex::memory::GuestPtr<const uint32_t*>(base, phys_addr + slot.ucode_byte_offset);
      std::memcpy(slot.unpatched_ucode_be.data(), guest_ucode, slot.ucode_byte_size);
      rex::memory::copy_and_swap(slot.unpatched_ucode_words.data(), guest_ucode, ucode_dwords);
    }

    // Read original saved_vfetch from VariantCacheSlot if flags & 1, else from ucode words.
    if (slot.n_vf > 0u) {
      slot.saved_vfetch.resize(slot.n_vf);
      if ((flags & 0x1u) != 0u) {
        const uint32_t saved_addr = vs_addr + 68u + s * 416u;
        for (uint32_t i = 0; i < slot.n_vf; ++i) {
          slot.saved_vfetch[i][0] = LoadGuestU32(base, saved_addr + i * 12u + 0u);
          slot.saved_vfetch[i][1] = LoadGuestU32(base, saved_addr + i * 12u + 4u);
          slot.saved_vfetch[i][2] = LoadGuestU32(base, saved_addr + i * 12u + 8u);
        }
      } else {
        const size_t total_slots = slot.unpatched_ucode_words.size() / 3u;
        for (uint32_t i = 0; i < slot.n_vf; ++i) {
          const uint32_t idx = slot.patch_table[i] & 0xFFFu;
          if (idx < total_slots) {
            slot.saved_vfetch[i][0] = slot.unpatched_ucode_words[idx * 3u + 0];
            slot.saved_vfetch[i][1] = slot.unpatched_ucode_words[idx * 3u + 1];
            slot.saved_vfetch[i][2] = slot.unpatched_ucode_words[idx * 3u + 2];
          }
        }
      }
    }

    // In-place patching by sub_8233F5D0 may have already modified guest pPhys if this
    // shader was reconstructed lazily after a draw; restore unpatched vfetch entries into
    // unpatched_ucode_words/be using saved_vfetch so host patching always starts clean.
    if ((flags & 0x1u) != 0u && slot.n_vf > 0u) {
      const size_t total_slots = slot.unpatched_ucode_words.size() / 3u;
      for (uint32_t i = 0; i < slot.n_vf && i < slot.patch_table.size(); ++i) {
        const uint32_t idx = slot.patch_table[i] & 0xFFFu;
        if (idx < total_slots) {
          slot.unpatched_ucode_words[idx * 3u + 0] = slot.saved_vfetch[i][0];
          slot.unpatched_ucode_words[idx * 3u + 1] = slot.saved_vfetch[i][1];
          slot.unpatched_ucode_words[idx * 3u + 2] = slot.saved_vfetch[i][2];
          slot.unpatched_ucode_be[idx * 3u + 0] = rex::byte_swap(slot.saved_vfetch[i][0]);
          slot.unpatched_ucode_be[idx * 3u + 1] = rex::byte_swap(slot.saved_vfetch[i][1]);
          slot.unpatched_ucode_be[idx * 3u + 2] = rex::byte_swap(slot.saved_vfetch[i][2]);
        }
      }
    }
  }

  vs->literal_constants =
      ParseSection1LiteralConstants(vs->container_bytes, base, phys_addr, physical_size);
  if (!vs->literal_constants.empty()) {
    vs_literal_spans_ += vs->literal_constants.size();
    for (const auto& sp : vs->literal_constants) {
      vs_literal_min_reg_ = std::min<uint32_t>(vs_literal_min_reg_, sp.start_vec4_reg);
      vs_literal_max_reg_ = std::max<uint32_t>(vs_literal_max_reg_, sp.start_vec4_reg);
    }
  }

  vs_by_addr_[vs_addr] = vs;
  return vs;
}

std::shared_ptr<GuestPixelShader> ShaderManager::GetOrRegisterPsLocked(uint8_t* base,
                                                                       uint32_t ps_addr,
                                                                       uint32_t func_addr_hint) {
  if (!base || !IsPlausibleGuestAddr(ps_addr)) {
    return nullptr;
  }
  if (auto it = ps_by_addr_.find(ps_addr); it != ps_by_addr_.end()) {
    return it->second;
  }

  // Verified from sub_8232D5C8 / sub_8232D590:
  //   pPS + 24 = pPhys, pPS + 40 = container (since flags & 1 == 0).
  const uint32_t container_addr = ps_addr + 40u;
  const uint32_t phys_addr = LoadGuestU32(base, ps_addr + 24u);
  const uint32_t flags = LoadGuestU32(base, container_addr + 0u);
  const uint32_t cached_size = LoadGuestU32(base, container_addr + 4u);
  const uint32_t physical_size = LoadGuestU32(base, container_addr + 8u);
  if (!IsPlausibleGuestAddr(phys_addr) || cached_size < 32u || cached_size > (1u << 20) ||
      physical_size == 0u || physical_size > (1u << 20)) {
    return nullptr;
  }

  std::vector<uint8_t> container(cached_size);
  std::memcpy(container.data(), rex::memory::GuestPtr<const uint8_t*>(base, container_addr),
              cached_size);

  const uint32_t sub_off = ReadBE32(container.data() + 24u);
  if (uint64_t(sub_off) + 32u > cached_size) {
    return nullptr;
  }
  const uint8_t* sub = container.data() + sub_off;

  auto ps = std::make_shared<GuestPixelShader>();
  ps->host_id = next_host_id_++;
  ps->guest_addr = ps_addr;
  ps->func_addr = func_addr_hint;
  ps->phys_addr = phys_addr;
  ps->flags = flags;
  ps->sub_offset = sub_off;
  ps->ucode_byte_offset = ReadBE32(sub + 0u);
  ps->ucode_byte_size = ReadBE32(sub + 4u);
  ps->sq_program_cntl = ReadBE32(sub + 8u);
  ps->sq_context_misc = ReadBE32(sub + 12u);
  ps->interp_hdr20 = ReadBE32(sub + 20u);
  ps->sq_interpolator_cntl = ReadBE32(sub + 24u);
  ps->flags_28 = ReadBE32(sub + 28u);

  const uint32_t ps_in_count = (ps->interp_hdr20 >> 5) & 0x1Fu;
  if (uint64_t(sub_off) + 32u + uint64_t(ps_in_count) * 4u <= cached_size) {
    ps->ps_in_table.resize(ps_in_count);
    for (uint32_t i = 0; i < ps_in_count; ++i) {
      ps->ps_in_table[i] = ReadBE32(sub + 32u + i * 4u);
    }
  }
  ps->ps_interp_sig_id = InternPsInterpSignatureLocked(ps->interp_hdr20, ps->ps_in_table);

  if (uint64_t(ps->ucode_byte_offset) + ps->ucode_byte_size <= physical_size &&
      (ps->ucode_byte_size % 4u) == 0u && ps->ucode_byte_size > 0u) {
    const uint32_t ucode_dwords = ps->ucode_byte_size / 4u;
    ps->ucode_words.resize(ucode_dwords);
    const auto* guest_ucode =
        rex::memory::GuestPtr<const uint32_t*>(base, phys_addr + ps->ucode_byte_offset);
    rex::memory::copy_and_swap(ps->ucode_words.data(), guest_ucode, ucode_dwords);
    ps->ucode_hash = XXH3_64bits(ps->ucode_words.data(), ps->ucode_byte_size);
  }

  ps->literal_constants = ParseSection1LiteralConstants(container, base, phys_addr, physical_size);
  if (!ps->literal_constants.empty()) {
    ps_literal_spans_ += ps->literal_constants.size();
    for (const auto& sp : ps->literal_constants) {
      ps_literal_min_reg_ = std::min<uint32_t>(ps_literal_min_reg_, sp.start_vec4_reg);
      ps_literal_max_reg_ = std::max<uint32_t>(ps_literal_max_reg_, sp.start_vec4_reg);
    }
  }

  ps_by_addr_[ps_addr] = ps;
  return ps;
}

std::shared_ptr<GuestVertexDeclaration> ShaderManager::GetOrRegisterVDeclLocked(
    uint8_t* base, uint32_t vdecl_addr) {
  if (!base || !IsPlausibleGuestAddr(vdecl_addr)) {
    return nullptr;
  }
  if (auto it = vdecl_by_addr_.find(vdecl_addr); it != vdecl_by_addr_.end()) {
    return it->second;
  }

  const uint32_t num_elems = LoadGuestU32(base, vdecl_addr + 24u);
  if (num_elems > 256u) {
    return nullptr;
  }

  auto vdecl = std::make_shared<GuestVertexDeclaration>();
  vdecl->host_id = next_host_id_++;
  vdecl->guest_addr = vdecl_addr;
  std::memcpy(vdecl->active_stream_mask.data(),
              rex::memory::GuestPtr<const uint8_t*>(base, vdecl_addr + 32u), 16);
  std::memcpy(&vdecl->active_mask_lo, vdecl->active_stream_mask.data(), 8);
  std::memcpy(&vdecl->active_mask_hi, vdecl->active_stream_mask.data() + 8, 8);
  vdecl->elements.resize(num_elems);
  for (uint32_t i = 0; i < num_elems; ++i) {
    const uint32_t eaddr = vdecl_addr + 52u + i * 12u;
    GuestVertexElem& el = vdecl->elements[i];
    el.stream = LoadGuestU16(base, eaddr + 0u);
    el.offset = LoadGuestU16(base, eaddr + 2u);
    el.type = LoadGuestU32(base, eaddr + 4u);
    el.method = LoadGuestU8(base, eaddr + 8u);
    el.usage = LoadGuestU8(base, eaddr + 9u);
    el.usage_index = LoadGuestU8(base, eaddr + 10u);
    el.pad = LoadGuestU8(base, eaddr + 11u);
  }

  vdecl_by_addr_[vdecl_addr] = vdecl;
  return vdecl;
}

void ShaderManager::OnCreateVertexShader(uint8_t* base, uint32_t func_addr, uint32_t vs_obj_addr) {
  if (!base || !IsPlausibleGuestAddr(vs_obj_addr)) {
    return;
  }
  std::lock_guard lock(mutex_);
  vs_by_addr_.erase(vs_obj_addr);
  GetOrRegisterVsLocked(base, vs_obj_addr, func_addr);
  registry_generation_.fetch_add(1, std::memory_order_release);
}

void ShaderManager::OnCreatePixelShader(uint8_t* base, uint32_t func_addr, uint32_t ps_obj_addr) {
  if (!base || !IsPlausibleGuestAddr(ps_obj_addr)) {
    return;
  }
  std::lock_guard lock(mutex_);
  ps_by_addr_.erase(ps_obj_addr);
  GetOrRegisterPsLocked(base, ps_obj_addr, func_addr);
  registry_generation_.fetch_add(1, std::memory_order_release);
}

void ShaderManager::OnCreateVertexDeclaration(uint8_t* base, uint32_t /*elems_addr*/,
                                              uint32_t vdecl_obj_addr) {
  if (!base || !IsPlausibleGuestAddr(vdecl_obj_addr)) {
    return;
  }
  std::lock_guard lock(mutex_);
  vdecl_by_addr_.erase(vdecl_obj_addr);
  GetOrRegisterVDeclLocked(base, vdecl_obj_addr);
  registry_generation_.fetch_add(1, std::memory_order_release);
}

void ShaderManager::OnResourceReleased(uint32_t res_addr) {
  if (!IsPlausibleGuestAddr(res_addr)) {
    return;
  }
  std::lock_guard lock(mutex_);
  const size_t removed = vs_by_addr_.erase(res_addr) + ps_by_addr_.erase(res_addr) +
                         vdecl_by_addr_.erase(res_addr);
  last_vs_variant_ = nullptr;
  if (removed != 0u) {
    registry_generation_.fetch_add(1, std::memory_order_release);
  }
}

const ShaderManager::PatchedVsVariant& ShaderManager::GetOrPatchVsVariantLocked(
    const GuestVertexShader& vs, uint8_t slot_idx, const GuestVertexDeclaration* vdecl,
    const std::array<uint8_t, 16>& strides, const GuestPixelShader* ps, bool interp_mismatch,
    bool force_interp_strip) {
  const GuestVsSlot& slot = vs.slots[slot_idx];
  const bool run_interp_strip =
      (interp_mismatch || force_interp_strip) &&
      ((slot.sq_program_cntl >> 24) & 7u) != 7u && (slot.interp_hdr20 & 0x40000u) == 0u &&
      (!ps || (ps->interp_hdr20 & 0x20000u) == 0u);

  uint64_t strides_lo = 0;
  uint64_t strides_hi = 0;
  std::memcpy(&strides_lo, strides.data(), 8);
  std::memcpy(&strides_hi, strides.data() + 8, 8);
  if (vdecl) {
    strides_lo &= vdecl->active_mask_lo;
    strides_hi &= vdecl->active_mask_hi;
  } else {
    strides_lo = 0;
    strides_hi = 0;
  }

  NativeVsVariantKey key{};
  key.vs_host_id = vs.host_id;
  key.vdecl_host_id = vdecl ? vdecl->host_id : 0u;
  key.masked_strides_lo = strides_lo;
  key.masked_strides_hi = strides_hi;
  key.ps_interp_sig_id = run_interp_strip ? (ps ? ps->ps_interp_sig_id : 1u) : 0u;
  key.vs_slot = slot_idx;

  if (last_vs_variant_ && key == last_vs_key_) {
    return *last_vs_variant_;
  }
  if (auto it = vs_variants_.find(key); it != vs_variants_.end()) {
    last_vs_key_ = key;
    last_vs_variant_ = &it->second;
    return it->second;
  }

  PatchedVsVariant variant;
  variant.words_host = slot.unpatched_ucode_words;
  variant.patched_sq_program_cntl = slot.sq_program_cntl;

  if (run_interp_strip) {
    variant.interp_stripped = PatchVsInterpolators(vs, slot, ps, variant.words_host,
                                                   variant.patched_sq_program_cntl);
  }
  // sub_8233EAD0 unconditionally reads slot's patch table; flags & 0x40 shaders have n_vf == 0.
  PatchVsVFetch(slot, vdecl, strides, variant.words_host);

  variant.words_be.resize(variant.words_host.size());
  rex::memory::copy_and_swap(variant.words_be.data(), variant.words_host.data(),
                             variant.words_host.size());
  variant.ucode_hash =
      variant.words_host.empty()
          ? 0u
          : XXH3_64bits(variant.words_host.data(), variant.words_host.size() * sizeof(uint32_t));

  auto [it, _] = vs_variants_.emplace(key, std::move(variant));
  last_vs_key_ = key;
  last_vs_variant_ = &it->second;
  return it->second;
}

ShaderManager::CachedSpirvEntry* ShaderManager::GetOrAnalyzeShaderLocked(
    rex::graphics::xenos::ShaderType type, uint64_t ucode_hash,
    std::span<const uint32_t> words_host, uint32_t scale_x, uint32_t scale_y) {
  const ShaderCacheKey cache_key{
      ucode_hash, type, static_cast<uint8_t>(scale_x ? scale_x : 1u),
      static_cast<uint8_t>(scale_y ? scale_y : 1u)};
  if (auto it = analyzed_shaders_.find(cache_key); it != analyzed_shaders_.end()) {
    return &it->second;
  }

  if (std::string invalid = ValidateUcodeForAnalysis(words_host); !invalid.empty()) {
    REXLOG_WARN("ShaderManager: rejected {} ucode hash=0x{:016X}: {}",
                type == rex::graphics::xenos::ShaderType::kPixel ? "PS" : "VS", ucode_hash,
                invalid);
    return nullptr;
  }

  const uint64_t t0 = PerfNowNs();
  CachedSpirvEntry entry;
  entry.shader = std::make_unique<rex::graphics::SpirvShader>(
      type, ucode_hash, words_host.data(), words_host.size(), std::endian::native);
  rex::string::StringBuffer disasm_buf;
  entry.shader->AnalyzeUcode(disasm_buf);
  entry.scale_x = cache_key.scale_x;
  entry.scale_y = cache_key.scale_y;
  auto [it, _] = analyzed_shaders_.emplace(cache_key, std::move(entry));
  GuestCreation().translate_ns.fetch_add(PerfNowNs() - t0, std::memory_order_relaxed);
  return &it->second;
}

void ShaderManager::AdoptPrewarmedShader(
    rex::graphics::xenos::ShaderType type, uint64_t ucode_hash, uint32_t scale_x,
    uint32_t scale_y, std::unique_ptr<rex::graphics::SpirvShader> shader,
    std::vector<std::pair<uint64_t, std::vector<uint32_t>>> spirv_by_mod) {
  if (!shader || spirv_by_mod.empty()) {
    return;
  }
  const ShaderCacheKey cache_key{ucode_hash, type, static_cast<uint8_t>(scale_x ? scale_x : 1u),
                                 static_cast<uint8_t>(scale_y ? scale_y : 1u)};
  std::lock_guard lock(mutex_);
  if (!vulkan_device_) {
    return;
  }
  auto it = analyzed_shaders_.find(cache_key);
  if (it == analyzed_shaders_.end()) {
    CachedSpirvEntry entry;
    entry.shader = std::move(shader);
    entry.scale_x = cache_key.scale_x;
    entry.scale_y = cache_key.scale_y;
    for (auto& [mod, words] : spirv_by_mod) {
      entry.prewarmed_mods.insert(mod);
      entry.spirv_by_mod.emplace(mod, std::move(words));
    }
    analyzed_shaders_.emplace(cache_key, std::move(entry));
    return;
  }
  // The draw path analyzed this shader first. Its SpirvShader only has texture / sampler
  // bindings after one successful translation; without one, leave the entry alone.
  CachedSpirvEntry& entry = it->second;
  if (entry.spirv_by_mod.empty()) {
    return;
  }
  for (auto& [mod, words] : spirv_by_mod) {
    if (entry.spirv_by_mod.emplace(mod, std::move(words)).second) {
      entry.prewarmed_mods.insert(mod);
    }
  }
}

std::span<const uint32_t> ShaderManager::GetOrTranslateSpirvLocked(
    CachedSpirvEntry& entry, uint64_t mod_value,
    rex::graphics::SpirvShaderTranslator& translator) {
  if (auto it = entry.spirv_by_mod.find(mod_value); it != entry.spirv_by_mod.end()) {
    if (!entry.prewarmed_mods.empty() && entry.prewarmed_mods.erase(mod_value)) {
      GuestCreation().prewarm_shader_hits.fetch_add(1, std::memory_order_relaxed);
      DumpSpirvTranslation(*entry.shader, mod_value, it->second);
    }
    return it->second;
  }
  const uint64_t t0 = PerfNowNs();
  EnsureTranslatorLocked();
  rex::graphics::Shader::Translation* tr = entry.shader->GetOrCreateTranslation(mod_value);
  if (!tr) {
    return {};
  }
  if (!translator.TranslateAnalyzedShader(*tr) || !tr->is_valid()) {
    std::string reason;
    for (const auto& err : tr->errors()) {
      if (!reason.empty()) reason += "; ";
      reason += err.message;
    }
    REXLOG_WARN("ShaderManager: failed to translate {} hash=0x{:016X} mod=0x{:016X}: {}",
                entry.shader->type() == rex::graphics::xenos::ShaderType::kPixel ? "PS" : "VS",
                entry.shader->ucode_data_hash(), mod_value, reason);
    return {};
  }
  const auto& bin = tr->translated_binary();
  if (bin.size() < 20 || (bin.size() % 4u) != 0u) {
    return {};
  }
  std::vector<uint32_t> words(bin.size() / 4u);
  std::memcpy(words.data(), bin.data(), bin.size());
  auto [it, _] = entry.spirv_by_mod.emplace(mod_value, std::move(words));
  GuestCreationStats& gs = GuestCreation();
  gs.translations.fetch_add(1, std::memory_order_relaxed);
  gs.translate_ns.fetch_add(PerfNowNs() - t0, std::memory_order_relaxed);
  ShaderStorage::Get().RecordShader(entry.shader->type(), entry.scale_x, entry.scale_y,
                                    entry.shader->ucode_data_hash(), entry.shader->ucode_data(),
                                    mod_value, PipelineCache::SpirvHash(it->second));
  DumpSpirvTranslation(*entry.shader, mod_value, it->second);
  return it->second;
}

TranslatedShader ShaderManager::GetVertexShader(
    uint8_t* base, uint32_t dev, rex::graphics::xenos::PrimitiveType prim_type,
    std::optional<uint8_t> override_stream0_dword_stride) {
  TranslatedShader vs_out;
  TranslatedShader ps_out;
  if (!ResolveDrawShaders(base, dev, prim_type, override_stream0_dword_stride, vs_out, ps_out)) {
    return {};
  }
  return vs_out;
}

TranslatedShader ShaderManager::GetPixelShader(uint8_t* base, uint32_t dev,
                                               rex::graphics::xenos::PrimitiveType prim_type) {
  TranslatedShader vs_out;
  TranslatedShader ps_out;
  if (!ResolveDrawShaders(base, dev, prim_type, std::nullopt, vs_out, ps_out)) {
    return {};
  }
  return ps_out;
}

bool ShaderManager::ResolveDrawShaders(uint8_t* base, uint32_t dev,
                                       rex::graphics::xenos::PrimitiveType prim_type,
                                       std::optional<uint8_t> override_stream0_dword_stride,
                                       TranslatedShader& out_vs, TranslatedShader& out_ps,
                                       uint32_t draw_scale_x, uint32_t draw_scale_y) {
  out_vs = {};
  out_ps = {};
  if (!base || !IsPlausibleGuestAddr(dev)) {
    return false;
  }

  const uint32_t vs_addr = LoadGuestU32(base, dev + 13072u);
  const uint32_t ps_addr = LoadGuestU32(base, dev + 13068u);
  const uint32_t vdecl_addr = LoadGuestU32(base, dev + 12240u);
  if (!IsPlausibleGuestAddr(vs_addr)) {
    return false;
  }

  std::array<uint8_t, 16> strides{};
  std::memcpy(strides.data(), rex::memory::GuestPtr<const uint8_t*>(base, dev + 12904u), 16);
  if (override_stream0_dword_stride.has_value()) {
    strides[0] = *override_stream0_dword_stride;
  }

  rex::graphics::reg::RB_SURFACE_INFO surface_info{};
  surface_info.value = LoadGuestU32(base, dev + 10368u);
  rex::graphics::reg::RB_DEPTHCONTROL depth_control{};
  depth_control.value = LoadGuestU32(base, dev + 10548u);
  rex::graphics::reg::RB_COLORCONTROL color_control{};
  color_control.value = LoadGuestU32(base, dev + 10556u);
  rex::graphics::reg::PA_CL_CLIP_CNTL clip_cntl{};
  clip_cntl.value = LoadGuestU32(base, dev + 10564u);

  std::lock_guard lock(mutex_);
  EnsureTranslatorLocked();
  const bool use_scaled = (draw_scale_x > 1u || draw_scale_y > 1u) && translator_scaled_;
  const uint32_t eff_sx = use_scaled ? scale_x_ : 1u;
  const uint32_t eff_sy = use_scaled ? scale_y_ : 1u;
  rex::graphics::SpirvShaderTranslator& translator = GetTranslatorLocked(eff_sx, eff_sy);

  auto vs = GetOrRegisterVsLocked(base, vs_addr, 0u);
  if (!vs) {
    return false;
  }
  auto ps = IsPlausibleGuestAddr(ps_addr) ? GetOrRegisterPsLocked(base, ps_addr, 0u) : nullptr;
  auto vdecl = IsPlausibleGuestAddr(vdecl_addr) ? GetOrRegisterVDeclLocked(base, vdecl_addr) : nullptr;

  const uint8_t slot_idx = (!ps && (vs->flags & 0x20u) != 0u && vs->slot_count > 1u) ? 1u : 0u;
  const GuestVsSlot& slot = vs->slots[slot_idx];
  const bool interp_mismatch =
      ps ? ((slot.interp_hdr20 & 0x603FFu) != (ps->interp_hdr20 & 0x603FFu))
         : ((slot.interp_hdr20 & 0x1Fu) != 0u);

  const PatchedVsVariant& variant = GetOrPatchVsVariantLocked(
      *vs, slot_idx, vdecl.get(), strides, ps.get(), interp_mismatch, false);

  CachedSpirvEntry* vs_entry = GetOrAnalyzeShaderLocked(
      rex::graphics::xenos::ShaderType::kVertex, variant.ucode_hash, variant.words_host,
      eff_sx, eff_sy);
  if (!vs_entry) {
    return false;
  }

  // Synthesize SQ_PROGRAM_CNTL, SQ_CONTEXT_MISC, and SQ_INTERPOLATOR_CNTL from shaders
  // (matches sub_8233F710 combination of vs_sub and ps_sub).
  rex::graphics::reg::SQ_PROGRAM_CNTL sq_prog{};
  sq_prog.value = variant.patched_sq_program_cntl | (ps ? ps->sq_program_cntl : 0u);
  rex::graphics::reg::SQ_CONTEXT_MISC sq_ctx{};
  sq_ctx.value = slot.sq_context_misc | (ps ? ps->sq_context_misc : 0u);
  rex::graphics::reg::SQ_INTERPOLATOR_CNTL sq_interp{};
  sq_interp.value = ps ? ps->sq_interpolator_cntl : 0u;

  CachedSpirvEntry* ps_entry = nullptr;
  uint32_t param_gen_pos = UINT32_MAX;
  uint32_t interpolator_mask = 0u;
  if (ps && !ps->ucode_words.empty() && !debug_null_ps_) {
    ps_entry = GetOrAnalyzeShaderLocked(rex::graphics::xenos::ShaderType::kPixel, ps->ucode_hash,
                                        ps->ucode_words, eff_sx, eff_sy);
    if (ps_entry) {
      interpolator_mask =
          vs_entry->shader->writes_interpolators() &
          ps_entry->shader->GetInterpolatorInputMask(sq_prog, sq_ctx, param_gen_pos);
    }
  } else {
    interpolator_mask = vs_entry->shader->writes_interpolators();
  }

  // VS modification (matches VulkanPipelineCache::GetCurrentVertexShaderModification).
  rex::graphics::SpirvShaderTranslator::Modification vs_mod(
      translator.GetDefaultVertexShaderModification(
          vs_entry->shader->GetDynamicAddressableRegisterCount(sq_prog.vs_num_reg),
          rex::graphics::Shader::HostVertexShaderType::kVertex));
  vs_mod.vertex.interpolator_mask = interpolator_mask;
  const bool clip_dist_supported =
      vulkan_device_ ? vulkan_device_->properties().shaderClipDistance != VK_FALSE : false;
  const bool cull_dist_supported =
      vulkan_device_ ? vulkan_device_->properties().shaderCullDistance != VK_FALSE : false;
  uint32_t user_clip_planes = clip_cntl.clip_disable ? 0u : uint32_t(clip_cntl.ucp_ena);
  if (user_clip_planes != 0u) {
    if (clip_cntl.ucp_cull_only_ena && cull_dist_supported) {
      vs_mod.vertex.user_clip_plane_cull = 1u;
    } else if (!clip_dist_supported && cull_dist_supported) {
      vs_mod.vertex.user_clip_plane_cull = 1u;
    } else if (!clip_dist_supported) {
      user_clip_planes = 0u;
      vs_mod.vertex.user_clip_plane_cull = 0u;
    } else {
      vs_mod.vertex.user_clip_plane_cull = 0u;
    }
  }
  vs_mod.vertex.user_clip_plane_count = rex::bit_count(user_clip_planes);
  vs_mod.vertex.point_ps_ucp_mode = clip_cntl.ps_ucp_mode;
  vs_mod.vertex.output_point_parameters =
      uint32_t((vs_entry->shader->writes_point_size_edge_flag_kill_vertex() & 0b001u) &&
               prim_type == rex::graphics::xenos::PrimitiveType::kPointList);
  vs_mod.vertex.vertex_kill_and =
      uint32_t(cull_dist_supported &&
               (vs_entry->shader->writes_point_size_edge_flag_kill_vertex() & 0b100u) &&
               !clip_cntl.vtx_kill_or);

  out_vs.spirv_words = GetOrTranslateSpirvLocked(*vs_entry, vs_mod.value, translator);
  out_vs.ucode_hash = variant.ucode_hash;
  out_vs.modification = vs_mod.value;
  out_vs.shader = vs_entry->shader.get();
  out_vs.literal_constants = &vs->literal_constants;
  out_vs.sq_program_cntl = sq_prog.value;
  out_vs.sq_context_misc = sq_ctx.value;
  out_vs.sq_interpolator_cntl = sq_interp.value;

  if (ps_entry) {
    rex::graphics::SpirvShaderTranslator::Modification ps_mod(
        translator.GetDefaultPixelShaderModification(
            ps_entry->shader->GetDynamicAddressableRegisterCount(sq_prog.ps_num_reg)));
    ps_mod.pixel.interpolator_mask = interpolator_mask;
    ps_mod.pixel.interpolators_centroid =
        interpolator_mask &
        ~rex::graphics::xenos::GetInterpolatorSamplingPattern(
            surface_info.msaa_samples, sq_ctx.sc_sample_cntl, sq_interp.sampling_pattern);
    if (param_gen_pos < rex::graphics::xenos::kMaxInterpolators) {
      ps_mod.pixel.param_gen_enable = 1u;
      ps_mod.pixel.param_gen_interpolator = param_gen_pos;
      ps_mod.pixel.param_gen_point =
          uint32_t(prim_type == rex::graphics::xenos::PrimitiveType::kPointList);
    }
    const bool alpha_dependent =
        color_control.alpha_test_enable != 0 || color_control.alpha_to_mask_enable != 0;
    if (ps_entry->shader->implicit_early_z_write_allowed() &&
        (!ps_entry->shader->writes_color_target(0) || !alpha_dependent)) {
      ps_mod.pixel.depth_stencil_mode =
          rex::graphics::SpirvShaderTranslator::Modification::DepthStencilMode::kEarlyHint;
    } else {
      ps_mod.pixel.depth_stencil_mode =
          rex::graphics::SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers;
    }

    out_ps.spirv_words = GetOrTranslateSpirvLocked(*ps_entry, ps_mod.value, translator);
    out_ps.ucode_hash = ps->ucode_hash;
    out_ps.modification = ps_mod.value;
    out_ps.shader = ps_entry->shader.get();
    out_ps.literal_constants = &ps->literal_constants;
    out_ps.sq_program_cntl = sq_prog.value;
    out_ps.sq_context_misc = sq_ctx.value;
    out_ps.sq_interpolator_cntl = sq_interp.value;
  } else {
    using DepthStencilMode = rex::graphics::SpirvShaderTranslator::Modification::DepthStencilMode;
    const auto mode = DepthStencilMode::kEarlyHint;
    auto it = depth_only_ps_spirv_.find(uint32_t(mode));
    if (it == depth_only_ps_spirv_.end()) {
      std::vector<uint8_t> bin = translator_1x_->CreateDepthOnlyFragmentShader(mode);
      if (bin.size() >= 20 && (bin.size() % 4u) == 0u) {
        std::vector<uint32_t> words(bin.size() / 4u);
        std::memcpy(words.data(), bin.data(), bin.size());
        it = depth_only_ps_spirv_.emplace(uint32_t(mode), std::move(words)).first;
      }
    }
    if (it != depth_only_ps_spirv_.end()) {
      out_ps.spirv_words = it->second;
      out_ps.sq_program_cntl = sq_prog.value;
      out_ps.sq_context_misc = sq_ctx.value;
    }
  }

  return out_vs.valid();
}

void ShaderManager::OnCreateShaderForTest(bool is_pixel, uint8_t* base, uint32_t func_addr) {
  std::lock_guard lock(mutex_);
  shader_test_enabled_ = true;
  if (is_pixel) {
    ++shader_test_ps_calls_;
  } else {
    ++shader_test_vs_calls_;
  }

  EnsureTranslatorLocked();

  auto record_failure = [&](uint64_t hash, uint32_t size_bytes, std::string reason) {
    if (is_pixel) {
      ++shader_test_ps_failed_;
    } else {
      ++shader_test_vs_failed_;
    }
    if (shader_test_failures_.size() < kMaxRecordedShaderTestFailures) {
      shader_test_failures_.push_back({is_pixel, hash, size_bytes, std::move(reason)});
    }
  };

  if (!base || !IsPlausibleGuestAddr(func_addr)) {
    ++shader_test_bad_headers_;
    record_failure(0, 0, "null base or invalid pFunction address");
    return;
  }

  const uint32_t ucode_offset = LoadGuestU32(base, func_addr + 4u);
  const uint32_t ucode_size = LoadGuestU32(base, func_addr + 8u);
  constexpr uint32_t kMaxReasonableBytes = 1u << 20;
  const uint64_t ucode_begin = uint64_t(func_addr) + ucode_offset;
  if (ucode_offset < 12u || ucode_offset >= kMaxReasonableBytes || ucode_size == 0u ||
      ucode_size > kMaxReasonableBytes || (ucode_size % 4u) != 0u ||
      ucode_begin + ucode_size > 0x1'0000'0000ull ||
      !IsPlausibleGuestAddr(uint32_t(ucode_begin))) {
    ++shader_test_bad_headers_;
    record_failure(0, ucode_size,
                   "invalid shader container header (offset=" + std::to_string(ucode_offset) +
                       ", size=" + std::to_string(ucode_size) + ")");
    return;
  }

  uint32_t program_offset = 0;
  uint32_t program_size = ucode_size;
  const uint32_t desc_offset = ucode_offset >= 0x1Cu ? LoadGuestU32(base, func_addr + 0x18u) : 0u;
  if (desc_offset >= 0x1Cu && uint64_t(desc_offset) + 8u <= ucode_offset) {
    const uint32_t desc_prog_offset = LoadGuestU32(base, func_addr + desc_offset);
    const uint32_t desc_prog_size = LoadGuestU32(base, func_addr + desc_offset + 4u);
    if ((desc_prog_offset % 4u) == 0u && desc_prog_size != 0u && (desc_prog_size % 4u) == 0u &&
        uint64_t(desc_prog_offset) + desc_prog_size <= ucode_size) {
      program_offset = desc_prog_offset;
      program_size = desc_prog_size;
    } else {
      ++shader_test_bad_descriptors_;
    }
  } else {
    ++shader_test_bad_descriptors_;
  }

  const uint8_t* ucode_ptr =
      rex::memory::GuestPtr<const uint8_t*>(base, uint32_t(ucode_begin + program_offset));
  const uint64_t hash = HashUcodeBytes(ucode_ptr, program_size);
  auto& seen = is_pixel ? shader_test_ps_hashes_ : shader_test_vs_hashes_;
  if (!seen.insert(hash).second) {
    return;
  }
  if (program_offset != 0u) {
    ++shader_test_literal_prefixed_;
  }

  std::vector<uint32_t> ucode_words(program_size / 4u);
  rex::memory::copy_and_swap(ucode_words.data(), reinterpret_cast<const uint32_t*>(ucode_ptr),
                             ucode_words.size());

  if (std::string invalid = ValidateUcodeForAnalysis(ucode_words); !invalid.empty()) {
    ++shader_test_invalid_ucode_;
    REXLOG_WARN("ShaderManager: shader test skipped {} hash=0x{:016X} pFunction=0x{:08X} "
                "bytes={}: {}",
                is_pixel ? "PS" : "VS", hash, func_addr, program_size, invalid);
    if (shader_test_invalid_ucode_ <= kMaxDumpedInvalidShaders) {
      char path[64];
      std::snprintf(path, sizeof(path), "ssx_shader_reject_%s_%016llx.bin",
                    is_pixel ? "ps" : "vs", static_cast<unsigned long long>(hash));
      if (std::FILE* f = std::fopen(path, "wb")) {
        std::fwrite(rex::memory::GuestPtr<const uint8_t*>(base, func_addr), 1,
                    size_t(ucode_offset) + ucode_size, f);
        std::fclose(f);
      }
    }
    record_failure(hash, program_size, "invalid ucode: " + std::move(invalid));
    return;
  }

  const auto shader_type =
      is_pixel ? rex::graphics::xenos::ShaderType::kPixel : rex::graphics::xenos::ShaderType::kVertex;
  rex::graphics::SpirvShader shader(shader_type, hash, ucode_words.data(), ucode_words.size(),
                                    std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);

  const uint32_t dyn_regs = shader.GetDynamicAddressableRegisterCount(
      rex::graphics::xenos::kMaxShaderTempRegisters - 1u);
  rex::graphics::SpirvShaderTranslator& translator = GetTranslatorLocked(1u, 1u);
  rex::graphics::SpirvShaderTranslator::Modification mod;
  if (is_pixel) {
    mod = rex::graphics::SpirvShaderTranslator::Modification(
        translator.GetDefaultPixelShaderModification(dyn_regs));
    const uint32_t max_interp = std::min<uint32_t>(
        shader.uses_register_dynamic_addressing() ? rex::graphics::xenos::kMaxInterpolators
                                                  : shader.register_static_address_bound(),
        rex::graphics::xenos::kMaxInterpolators);
    mod.pixel.interpolator_mask = max_interp ? ((uint32_t(1) << max_interp) - 1u) : 0u;
  } else {
    mod = rex::graphics::SpirvShaderTranslator::Modification(
        translator.GetDefaultVertexShaderModification(dyn_regs));
    mod.vertex.interpolator_mask = shader.writes_interpolators();
  }

  rex::graphics::Shader::Translation* translation = shader.GetOrCreateTranslation(mod.value);
  if (!translation) {
    record_failure(hash, program_size, "GetOrCreateTranslation returned nullptr");
    return;
  }

  const bool translated = translator.TranslateAnalyzedShader(*translation);
  if (!translated || !translation->is_valid()) {
    std::string reason;
    for (const auto& err : translation->errors()) {
      if (!reason.empty()) reason += "; ";
      reason += err.message;
    }
    if (reason.empty()) {
      reason = "TranslateAnalyzedShader returned false";
    }
    record_failure(hash, program_size, std::move(reason));
    return;
  }

  const auto& bin = translation->translated_binary();
  if (bin.size() < 20 || (bin.size() % 4) != 0) {
    record_failure(hash, program_size,
                   "unexpected SPIR-V byte size (" + std::to_string(bin.size()) + ")");
    return;
  }
  uint32_t magic = 0;
  std::memcpy(&magic, bin.data(), sizeof(magic));
  if (magic != 0x07230203u) {
    record_failure(hash, program_size, "missing SPIR-V magic word 0x07230203");
    return;
  }

  if (spirv_tools_ok_ && spirv_tools_) {
    std::vector<uint32_t> spirv_words(bin.size() / 4);
    std::memcpy(spirv_words.data(), bin.data(), bin.size());
    std::string val_error;
    const spv_result_t res =
        spirv_tools_->Validate(spirv_words.data(), spirv_words.size(), &val_error);
    if (res != SPV_SUCCESS) {
      if (val_error.empty()) {
        val_error = "spvValidateBinary failed (" + std::to_string(int(res)) + ")";
      }
      record_failure(hash, program_size, std::move(val_error));
      return;
    }
  }

  if (is_pixel) {
    ++shader_test_ps_ok_;
  } else {
    ++shader_test_vs_ok_;
  }
}

ShaderTestSnapshot ShaderManager::GetShaderTestSnapshot() const {
  std::lock_guard lock(mutex_);
  ShaderTestSnapshot snap;
  snap.enabled = shader_test_enabled_;
  snap.spirv_tools_active = spirv_tools_ok_;
  snap.vs_calls = shader_test_vs_calls_;
  snap.ps_calls = shader_test_ps_calls_;
  snap.vs_translated_ok = shader_test_vs_ok_;
  snap.vs_failed = shader_test_vs_failed_;
  snap.ps_translated_ok = shader_test_ps_ok_;
  snap.ps_failed = shader_test_ps_failed_;
  snap.bad_headers = shader_test_bad_headers_;
  snap.invalid_ucode = shader_test_invalid_ucode_;
  snap.bad_descriptors = shader_test_bad_descriptors_;
  snap.literal_prefixed = shader_test_literal_prefixed_;
  snap.failures = shader_test_failures_;
  return snap;
}

void ShaderManager::VerifyPatchedBytesLocked(
    const char* path, uint8_t* base, uint32_t dev, const GuestVertexShader& vs, uint8_t slot_idx,
    const GuestVertexDeclaration* vdecl, const std::array<uint8_t, 16>& strides,
    const GuestPixelShader* ps, bool interp_mismatch, bool force_interp_strip,
    uint32_t guest_ucode_addr, std::optional<uint32_t> guest_sq_prog) {
  patch_test_enabled_ = true;
  if (slot_idx >= vs.slot_count) {
    return;
  }
  const GuestVsSlot& slot = vs.slots[slot_idx];
  if (slot.ucode_byte_size == 0u || !IsPlausibleGuestAddr(guest_ucode_addr)) {
    return;
  }

  const PatchedVsVariant& variant = GetOrPatchVsVariantLocked(
      vs, slot_idx, vdecl, strides, ps, interp_mismatch, force_interp_strip);
  if (variant.interp_stripped && std::strcmp(path, "F3C0") == 0) {
    ++f280_calls_;
  }

  const uint32_t ucode_dwords = uint32_t(variant.words_be.size());
  const auto* guest_ptr = rex::memory::GuestPtr<const uint32_t*>(base, guest_ucode_addr);

  ++parity_checks_;
  const NativeVsVariantKey& key = last_vs_key_;
  auto& kc = parity_key_counts_[key];

  uint32_t first_diff_dword = UINT32_MAX;
  if (std::memcmp(guest_ptr, variant.words_be.data(), ucode_dwords * sizeof(uint32_t)) != 0) {
    for (uint32_t i = 0; i < ucode_dwords; ++i) {
      if (guest_ptr[i] != variant.words_be[i]) {
        first_diff_dword = i;
        break;
      }
    }
  }

  bool sq_mismatch = false;
  if (guest_sq_prog.has_value() && *guest_sq_prog != variant.patched_sq_program_cntl) {
    sq_mismatch = true;
    ++sq_prog_mismatches_;
  }

  if (first_diff_dword == UINT32_MAX && !sq_mismatch) {
    ++parity_matches_;
    ++kc.matches;
    return;
  }

  ++parity_mismatches_;
  ++kc.mismatches;
  if (recorded_mismatch_keys_.insert(key).second &&
      mismatch_samples_.size() < kMaxRecordedPatchMismatches) {
    VsPatchMismatchSample sample;
    sample.key = key;
    sample.vs_addr = vs.guest_addr;
    sample.vdecl_addr = vdecl ? vdecl->guest_addr : 0u;
    sample.ps_addr = ps ? ps->guest_addr : LoadGuestU32(base, dev + 13068u);
    sample.path = path;
    sample.ucode_dwords = ucode_dwords;
    sample.first_diff_dword = first_diff_dword == UINT32_MAX ? 0u : first_diff_dword;
    sample.guest_word = first_diff_dword == UINT32_MAX
                            ? *guest_sq_prog
                            : rex::byte_swap(guest_ptr[first_diff_dword]);
    sample.host_word = first_diff_dword == UINT32_MAX
                           ? variant.patched_sq_program_cntl
                           : variant.words_host[first_diff_dword];
    if (sq_mismatch && first_diff_dword == UINT32_MAX) {
      sample.note = "sq_program_cntl mismatch only";
    } else if (sq_mismatch) {
      sample.note = "ucode + sq_program_cntl mismatch";
    }
    REXLOG_ERROR(
        "VS patch PARITY MISMATCH [{}]: vs_id={} (0x{:08X}) slot={} vdecl_id={} (0x{:08X}) "
        "strides_lo=0x{:016X} strides_hi=0x{:016X} ps_sig={} (ps=0x{:08X}) "
        "diff_dw={}/{} guest=0x{:08X} host=0x{:08X}{}",
        path, key.vs_host_id, sample.vs_addr, key.vs_slot, key.vdecl_host_id, sample.vdecl_addr,
        key.masked_strides_lo, key.masked_strides_hi, key.ps_interp_sig_id, sample.ps_addr,
        sample.first_diff_dword, sample.ucode_dwords, sample.guest_word, sample.host_word,
        sample.note.empty() ? "" : (" [" + sample.note + "]"));
    mismatch_samples_.push_back(std::move(sample));
  }
}

void ShaderManager::RecordF710Call(uint8_t* base, uint32_t dev, bool ran_f5d0_or_f3c0) {
  if (!base || !IsPlausibleGuestAddr(dev)) {
    return;
  }
  const uint32_t vs_addr = LoadGuestU32(base, dev + 13072u);
  if (!IsPlausibleGuestAddr(vs_addr)) {
    return;
  }
  const uint32_t ps_addr = LoadGuestU32(base, dev + 13068u);
  const uint32_t vdecl_addr = LoadGuestU32(base, dev + 12240u);

  std::array<uint8_t, 16> strides{};
  std::memcpy(strides.data(), rex::memory::GuestPtr<const uint8_t*>(base, dev + 12904u), 16);

  std::lock_guard lock(mutex_);
  patch_test_enabled_ = true;
  ++f710_calls_;

  auto vs = GetOrRegisterVsLocked(base, vs_addr, 0u);
  if (!vs) {
    return;
  }
  if ((vs->flags & 0x20u) != 0u) {
    ++dual_slot_calls_;
  }
  if ((vs->flags & 0x40u) != 0u) {
    ++prebaked_calls_;
    if (!ran_f5d0_or_f3c0) {
      // Pre-baked shader (flags & 0x40) took loc_8233FBF8 (bypassed F5D0/F3C0); verify
      // pass-through parity against pPhys + ucode_byte_offset.
      auto ps = IsPlausibleGuestAddr(ps_addr) ? GetOrRegisterPsLocked(base, ps_addr, 0u) : nullptr;
      auto vdecl =
          IsPlausibleGuestAddr(vdecl_addr) ? GetOrRegisterVDeclLocked(base, vdecl_addr) : nullptr;
      const uint8_t slot_idx = (!ps && (vs->flags & 0x20u) != 0u && vs->slot_count > 1u) ? 1u : 0u;
      if (slot_idx != 0u) {
        ++slot1_calls_;
      }
      const GuestVsSlot& slot = vs->slots[slot_idx];
      VerifyPatchedBytesLocked("PREBAKED", base, dev, *vs, slot_idx, vdecl.get(), strides, ps.get(),
                               false, false, vs->phys_addr + slot.ucode_byte_offset, std::nullopt);
    }
  }
}

void ShaderManager::VerifyGuestPatchedVsF5D0(uint8_t* base, uint32_t dev, uint32_t vs_addr,
                                            uint32_t vdecl_addr, uint32_t slot) {
  if (!base || !IsPlausibleGuestAddr(dev) || !IsPlausibleGuestAddr(vs_addr)) {
    return;
  }
  std::array<uint8_t, 16> strides{};
  std::memcpy(strides.data(), rex::memory::GuestPtr<const uint8_t*>(base, dev + 12904u), 16);

  std::lock_guard lock(mutex_);
  patch_test_enabled_ = true;
  ++f5d0_calls_;
  if (slot != 0u) {
    ++slot1_calls_;
  }
  auto vs = GetOrRegisterVsLocked(base, vs_addr, 0u);
  if (!vs || slot >= vs->slot_count) {
    return;
  }
  auto vdecl =
      IsPlausibleGuestAddr(vdecl_addr) ? GetOrRegisterVDeclLocked(base, vdecl_addr) : nullptr;
  const GuestVsSlot& vs_slot = vs->slots[slot];
  VerifyPatchedBytesLocked("F5D0", base, dev, *vs, uint8_t(slot), vdecl.get(), strides, nullptr,
                           false, false, vs->phys_addr + vs_slot.ucode_byte_offset, std::nullopt);
}

void ShaderManager::VerifyGuestPatchedVsF3C0(uint8_t* base, uint32_t dev, bool interp_mismatch,
                                            uint32_t vs_addr, uint32_t vdecl_addr,
                                            uint32_t vs_sub_addr, uint32_t ps_sub_addr,
                                            uint32_t slot, uint32_t ring_ucode_addr,
                                            uint32_t /*pre_sq_prog_vs*/,
                                            uint32_t post_sq_prog_vs) {
  if (!base || !IsPlausibleGuestAddr(dev) || !IsPlausibleGuestAddr(vs_addr)) {
    return;
  }
  std::array<uint8_t, 16> strides{};
  std::memcpy(strides.data(), rex::memory::GuestPtr<const uint8_t*>(base, dev + 12904u), 16);
  const uint32_t ps_addr = LoadGuestU32(base, dev + 13068u);

  std::lock_guard lock(mutex_);
  patch_test_enabled_ = true;
  ++f3c0_calls_;
  if (slot != 0u) {
    ++slot1_calls_;
  }
  auto vs = GetOrRegisterVsLocked(base, vs_addr, 0u);
  if (!vs || slot >= vs->slot_count) {
    return;
  }
  auto ps = (ps_sub_addr != 0u && IsPlausibleGuestAddr(ps_addr))
                ? GetOrRegisterPsLocked(base, ps_addr, 0u)
                : nullptr;
  auto vdecl =
      IsPlausibleGuestAddr(vdecl_addr) ? GetOrRegisterVDeclLocked(base, vdecl_addr) : nullptr;

  // When F3C0 runs with interp_mismatch, verify SQ_PROGRAM_CNTL updated by sub_8233F280 as well.
  const GuestVsSlot& vs_slot = vs->slots[slot];
  std::optional<uint32_t> expected_sq_prog;
  if (interp_mismatch && ((vs_slot.sq_program_cntl >> 24) & 7u) != 7u &&
      (vs_slot.interp_hdr20 & 0x40000u) == 0u &&
      (!ps || (ps->interp_hdr20 & 0x20000u) == 0u)) {
    expected_sq_prog = post_sq_prog_vs;
  }
  (void)vs_sub_addr;
  VerifyPatchedBytesLocked("F3C0", base, dev, *vs, uint8_t(slot), vdecl.get(), strides, ps.get(),
                           interp_mismatch, interp_mismatch, ring_ucode_addr, expected_sq_prog);
}

VsPatchTestSnapshot ShaderManager::GetVsPatchTestSnapshot() const {
  std::lock_guard lock(mutex_);
  VsPatchTestSnapshot snap;
  snap.enabled = patch_test_enabled_;
  snap.f710_calls = f710_calls_;
  snap.f5d0_calls = f5d0_calls_;
  snap.f3c0_calls = f3c0_calls_;
  snap.f280_interp_strip_calls = f280_calls_;
  snap.prebaked_calls = prebaked_calls_;
  snap.dual_slot_calls = dual_slot_calls_;
  snap.slot1_calls = slot1_calls_;
  snap.total_checks = parity_checks_;
  snap.total_matches = parity_matches_;
  snap.total_mismatches = parity_mismatches_;
  snap.sq_prog_mismatches = sq_prog_mismatches_;
  snap.distinct_keys = parity_key_counts_.size();
  for (const auto& [k, c] : parity_key_counts_) {
    if (c.mismatches == 0) {
      ++snap.distinct_keys_matched;
    } else {
      ++snap.distinct_keys_mismatched;
    }
  }
  snap.vs_literal_spans = vs_literal_spans_;
  snap.ps_literal_spans = ps_literal_spans_;
  snap.vs_literal_min_reg = vs_literal_min_reg_;
  snap.vs_literal_max_reg = vs_literal_max_reg_;
  snap.ps_literal_min_reg = ps_literal_min_reg_;
  snap.ps_literal_max_reg = ps_literal_max_reg_;
  snap.mismatches = mismatch_samples_;
  return snap;
}

void ShaderManager::LogPatchTestSummary() {
  const VsPatchTestSnapshot snap = GetVsPatchTestSnapshot();
  if (!snap.enabled && snap.total_checks == 0) {
    return;
  }
  if (patch_summary_logged_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  REXLOG_INFO(
      "ShaderManager VS patch parity summary: checks={} (matches={}, mismatches={}, "
      "sq_prog_mismatches={}), distinct_keys={} (matched={}, mismatched={}), "
      "F710={}, F5D0={}, F3C0={}, F280_strip={}, prebaked(0x40)={}, dual_slot(0x20)={}, slot1={}, "
      "VS_literals={}(reg {}..{}), PS_literals={}(reg {}..{})",
      snap.total_checks, snap.total_matches, snap.total_mismatches, snap.sq_prog_mismatches,
      snap.distinct_keys, snap.distinct_keys_matched, snap.distinct_keys_mismatched,
      snap.f710_calls, snap.f5d0_calls, snap.f3c0_calls, snap.f280_interp_strip_calls,
      snap.prebaked_calls, snap.dual_slot_calls, snap.slot1_calls, snap.vs_literal_spans,
      snap.vs_literal_spans ? snap.vs_literal_min_reg : 0u, snap.vs_literal_max_reg,
      snap.ps_literal_spans, snap.ps_literal_spans ? snap.ps_literal_min_reg : 0u,
      snap.ps_literal_max_reg);
  for (const auto& m : snap.mismatches) {
    REXLOG_WARN(
        "  mismatch [{}]: vs_id={} (0x{:08X}) slot={} vdecl_id={} (0x{:08X}) "
        "strides=0x{:016X}{:016X} ps_sig={} diff_dw={}/{} guest=0x{:08X} host=0x{:08X}",
        m.path, m.key.vs_host_id, m.vs_addr, m.key.vs_slot, m.key.vdecl_host_id, m.vdecl_addr,
        m.key.masked_strides_hi, m.key.masked_strides_lo, m.key.ps_interp_sig_id,
        m.first_diff_dword, m.ucode_dwords, m.guest_word, m.host_word);
  }
}

}  // namespace ssx::native
