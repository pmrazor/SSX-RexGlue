// ssx - runtime D3D9 call trace.
//
// Hooks the game's statically linked Xbox 360 d3d9.lib (0x82320048-0x8235080F)
// and selected engine wrappers / dead-code suspects to record:
//   1. Per-API call counts (total, active frames, max calls in a frame)
//   2. "Should never run" paths (D3D command buffers, EA cmdbuf wrappers,
//      direct-PM4 funcs, MemExport funcs, dead shader loaders) with caller LRs
//      and a one-shot REXLOG_WARN on first hit
//   3. Argument histograms (Resolve, EndTiling, CreateTexture, CreateRT/DS,
//      BeginTiling, Draw* primitive types, SetRenderTarget index, Query type,
//      D3DXCompileShader callers)
//   4. Shader creation counts and distinct microcode blob hashes (VS / PS)
//
// Disabled fast path is a single relaxed atomic bool check plus tail call to
// the original lifted function. When enabled (--ssx_d3d_trace=true), writes
// ssx_d3d_trace.txt next to the executable every 10 seconds and at exit.

#include "d3d_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(ssx_d3d_trace, false, "SSX",
                    "Trace guest D3D9 API calls and write ssx_d3d_trace.txt next to the exe "
                    "every 10 s and at exit.");

namespace {

// ============================================================================
// Guest Memory Helpers
// ============================================================================

inline bool IsPlausibleGuestAddr(uint32_t addr) noexcept {
  // Reject NULL and low guard pages; Xbox 360 user addresses start well above 0x10000.
  return addr >= 0x10000u;
}

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t guest_addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, guest_addr));
}

// ============================================================================
// Formatting / Enum Decoders
// ============================================================================

const char* TextureFormatName(uint32_t fmt) noexcept {
  static constexpr std::array<const char*, 64> kNames = {
      "1_REVERSE",              // 0
      "1",                      // 1
      "8",                      // 2
      "1_5_5_5",                // 3
      "5_6_5",                  // 4
      "6_5_5",                  // 5
      "8_8_8_8",                // 6
      "2_10_10_10",             // 7
      "8_A",                    // 8
      "8_B",                    // 9
      "8_8",                    // 10
      "Cr_Y1_Cb_Y0_REP",        // 11
      "Y1_Cr_Y0_Cb_REP",        // 12
      "16_16_EDRAM",            // 13
      "8_8_8_8_A",              // 14
      "4_4_4_4",                // 15
      "10_11_11",               // 16
      "11_11_10",               // 17
      "DXT1",                   // 18
      "DXT2_3",                 // 19
      "DXT4_5",                 // 20
      "16_16_16_16_EDRAM",      // 21
      "24_8",                   // 22
      "24_8_FLOAT",             // 23
      "16",                     // 24
      "16_16",                  // 25
      "16_16_16_16",            // 26
      "16_EXPAND",              // 27
      "16_16_EXPAND",           // 28
      "16_16_16_16_EXPAND",     // 29
      "16_FLOAT",               // 30
      "16_16_FLOAT",            // 31
      "16_16_16_16_FLOAT",      // 32
      "32",                     // 33
      "32_32",                  // 34
      "32_32_32_32",            // 35
      "32_FLOAT",               // 36
      "32_32_FLOAT",            // 37
      "32_32_32_32_FLOAT",      // 38
      "32_AS_8",                // 39
      "32_AS_8_8",              // 40
      "16_MPEG",                // 41
      "16_16_MPEG",             // 42
      "8_INTERLACED",           // 43
      "32_AS_8_INTERLACED",     // 44
      "32_AS_8_8_INTERLACED",   // 45
      "16_INTERLACED",          // 46
      "16_MPEG_INTERLACED",     // 47
      "16_16_MPEG_INTERLACED",  // 48
      "DXN",                    // 49
      "8_8_8_8_AS_16_16_16_16", // 50
      "DXT1_AS_16_16_16_16",    // 51
      "DXT2_3_AS_16_16_16_16",  // 52
      "DXT4_5_AS_16_16_16_16",  // 53
      "2_10_10_10_AS_16x4",     // 54
      "10_11_11_AS_16x4",       // 55
      "11_11_10_AS_16x4",       // 56
      "32_32_32_FLOAT",         // 57
      "DXT3A",                  // 58
      "DXT5A",                  // 59
      "CTX1",                   // 60
      "DXT3A_AS_1_1_1_1",       // 61
      "8_8_8_8_GAMMA_EDRAM",    // 62
      "2_10_10_10_FLOAT_EDRAM", // 63
  };
  return kNames[fmt & 0x3Fu];
}

const char* PrimitiveTypeName(uint32_t pt) noexcept {
  switch (pt) {
    case 0:  return "NONE";
    case 1:  return "POINTLIST";
    case 2:  return "LINELIST";
    case 3:  return "LINESTRIP";
    case 4:  return "TRIANGLELIST";
    case 5:  return "TRIANGLEFAN";
    case 6:  return "TRIANGLESTRIP";
    case 7:  return "TRIANGLEWITHWFLAGS";
    case 8:  return "RECTLIST";
    case 12: return "LINELOOP";
    case 13: return "QUADLIST";
    case 14: return "QUADSTRIP";
    case 15: return "POLYGON";
    default: return "UNKNOWN";
  }
}

const char* QueryTypeName(uint32_t qt) noexcept {
  switch (qt) {
    case 8:  return "EVENT";
    case 9:  return "OCCLUSION";
    case 10: return "TIMESTAMP";
    default: return "OTHER";
  }
}

const char* ResourceTypeName(uint32_t rtype) noexcept {
  // Verified from sub_82327C80 (CreateTexture helper).
  switch (rtype) {
    case 3:  return "2D";
    case 17: return "3D";
    case 18: return "Cube";
    case 19: return "Array";
    case 20: return "Line";
    default: return "Other";
  }
}

const char* MsaaName(uint32_t msaa) noexcept {
  switch (msaa) {
    case 0:  return "1x";
    case 1:  return "2x";
    case 2:  return "4x";
    default: return "?x";
  }
}

const char* FetchDimensionName(uint32_t dim, bool stacked) noexcept {
  switch (dim & 3u) {
    case 0:  return "1D";
    case 1:  return stacked ? "2DArray" : "2D";
    case 2:  return "3D";
    case 3:  return "Cube";
    default: return "?";
  }
}

inline int SignExtend6(uint32_t v) noexcept {
  v &= 0x3Fu;
  return (v & 0x20u) ? static_cast<int>(v | ~0x3Fu) : static_cast<int>(v);
}

// Decode Xenos GPUTEXTURE_FETCH_CONSTANT at pTex + 28..48 (verified from sub_823407C8).
std::string DescribeDestTexture(uint8_t* base, uint32_t tex_addr) {
  if (!IsPlausibleGuestAddr(tex_addr)) {
    return "<null>";
  }
  const uint32_t d0 = LoadGuestU32(base, tex_addr + 28);
  const uint32_t d1 = LoadGuestU32(base, tex_addr + 32);
  const uint32_t d2 = LoadGuestU32(base, tex_addr + 36);
  const uint32_t d3 = LoadGuestU32(base, tex_addr + 40);
  const uint32_t d5 = LoadGuestU32(base, tex_addr + 48);

  const uint32_t fmt = d1 & 0x3Fu;
  const bool tiled = ((d0 >> 31) & 1u) != 0;
  const uint32_t sign_x = (d0 >> 2) & 3u;
  const bool stacked = ((d1 >> 10) & 1u) != 0;
  const uint32_t dim = (d5 >> 9) & 3u;
  const int exp_adj = SignExtend6((d3 >> 13) & 0x3Fu);

  char buf[160];
  if (dim == 2) {  // 3D
    const uint32_t w = (d2 & 0x7FFu) + 1u;
    const uint32_t h = ((d2 >> 11) & 0x7FFu) + 1u;
    const uint32_t d = ((d2 >> 22) & 0x3FFu) + 1u;
    std::snprintf(buf, sizeof(buf), "3D fmt=%u(%s) %ux%ux%u tiled=%d sign=%u exp=%d", fmt,
                  TextureFormatName(fmt), w, h, d, tiled ? 1 : 0, sign_x, exp_adj);
  } else {
    const uint32_t w = (d2 & 0x1FFFu) + 1u;
    const uint32_t h = ((d2 >> 13) & 0x1FFFu) + 1u;
    const uint32_t slices = ((d2 >> 26) & 0x3Fu) + 1u;
    if (stacked || dim == 3) {
      std::snprintf(buf, sizeof(buf), "%s fmt=%u(%s) %ux%ux%u tiled=%d sign=%u exp=%d",
                    FetchDimensionName(dim, stacked), fmt, TextureFormatName(fmt), w, h, slices,
                    tiled ? 1 : 0, sign_x, exp_adj);
    } else {
      std::snprintf(buf, sizeof(buf), "%s fmt=%u(%s) %ux%u tiled=%d sign=%u exp=%d",
                    FetchDimensionName(dim, stacked), fmt, TextureFormatName(fmt), w, h,
                    tiled ? 1 : 0, sign_x, exp_adj);
    }
  }
  return std::string(buf);
}

// ============================================================================
// Bounded Histogram & Shader Tracking
// ============================================================================

constexpr size_t kMaxHistogramEntries = 64;

template <typename Key>
struct BoundedHistogram {
  std::unordered_map<Key, uint64_t> counts;
  uint64_t overflow_calls = 0;

  void Add(const Key& key) {
    auto it = counts.find(key);
    if (it != counts.end()) {
      ++it->second;
      return;
    }
    if (counts.size() < kMaxHistogramEntries) {
      counts.emplace(key, 1);
    } else {
      ++overflow_calls;
    }
  }
};

struct ShaderBlobStats {
  uint64_t calls = 0;
  uint64_t bad_header_calls = 0;
  uint32_t min_ucode_bytes = UINT32_MAX;
  uint32_t max_ucode_bytes = 0;
  uint64_t total_ucode_bytes = 0;
  std::unordered_set<uint64_t> distinct_hashes;
  BoundedHistogram<uint32_t> caller_lrs;
};

// 64-bit FNV-1a hash of raw guest microcode bytes (mixed with size to reduce collision risk).
uint64_t HashGuestBytes(uint8_t* base, uint32_t guest_addr, uint32_t size) noexcept {
  uint64_t h = 14695981039346656037ull ^ (static_cast<uint64_t>(size) * 0x9E3779B97F4A7C15ull);
  constexpr uint64_t kPrime = 1099511628211ull;
  // Guest memory can cross the 0xE0000000 physical offset boundary only theoretically,
  // but shader buffers are contiguous physical allocations; compute GuestPtr per chunk.
  const uint8_t* ptr = rex::memory::GuestPtr<const uint8_t*>(base, guest_addr);
  for (uint32_t i = 0; i < size; ++i) {
    h ^= ptr[i];
    h *= kPrime;
  }
  return h;
}

// ============================================================================
// API Registry (X-Macro Tables)
// ============================================================================

// Standard D3D9 APIs with simple call-count tracking (total, frames, max/frame).
// Hooked directly via macro; custom-decoded APIs are listed separately below.
#define SSX_D3D_SIMPLE_APIS(X)                                        \
  /* Lifecycle (Direct3D_CreateDevice is custom to also sync cvar) */ \
  X(82336330, "Lifecycle", "Device_AddRef")                           \
  X(82336358, "Lifecycle", "Device_Release")                          \
  X(823363E0, "Lifecycle", "AcquireThreadOwnership")                  \
  X(82336420, "Lifecycle", "ReleaseThreadOwnership")                  \
  X(823364C8, "Lifecycle", "D3DDevice_UnsetAll")                      \
  X(8233D768, "Lifecycle", "SyncToPresentationInterval")              \
  X(8234CB08, "Lifecycle", "PersistDisplay")                          \
  /* Sync / Fences */                                                 \
  X(8232C158, "Sync/Fences", "BlockUntilIdle")                        \
  X(8232C1D8, "Sync/Fences", "InsertFence")                           \
  X(8232C210, "Sync/Fences", "GetCurrentFence")                       \
  X(8232C258, "Sync/Fences", "BlockOnFence")                          \
  X(8232C2C0, "Sync/Fences", "IsFencePending")                        \
  X(8232C350, "Sync/Fences", "Resource_BlockUntilNotBusy")            \
  X(8232C3B8, "Sync/Fences", "Resource_IsBusy")                       \
  X(82336430, "Sync/Fences", "FlushHiZStencil")                       \
  X(823365E0, "Sync/Fences", "BlockOnAsyncResources")                 \
  X(82336940, "Sync/Fences", "SignalAsyncResources")                  \
  /* RT / DS / Viewport / Scissor / Clear */                          \
  X(82323250, "RT/DS/Clear/Resolve", "SetDepthStencilSurface")        \
  X(82322A58, "RT/DS/Clear/Resolve", "SetScissorRect")                \
  X(82322B50, "RT/DS/Clear/Resolve", "GetScissorRect")                \
  X(82322B78, "RT/DS/Clear/Resolve", "SetViewport")                   \
  X(82322BF8, "RT/DS/Clear/Resolve", "GetViewport")                   \
  X(823347A0, "RT/DS/Clear/Resolve", "Clear")                         \
  X(82334860, "RT/DS/Clear/Resolve", "ClearF")                        \
  /* Shaders & Input (CreateVS/PS & D3DXCompileShader are custom) */  \
  X(8232DA98, "Shaders/Input", "SetVertexShader")                     \
  X(8232D6B8, "Shaders/Input", "SetPixelShader")                      \
  X(8232DE30, "Shaders/Input", "CreateVertexDeclaration")             \
  X(8232DCF0, "Shaders/Input", "SetVertexDeclaration")                \
  X(82322C48, "Shaders/Input", "SetStreamSource")                     \
  X(82322D68, "Shaders/Input", "GetStreamSource")                     \
  X(82322DF0, "Shaders/Input", "SetIndices")                          \
  X(82322E80, "Shaders/Input", "GetIndices")                          \
  X(8232DEB0, "Shaders/Input", "SetShaderGPRAllocation")              \
  /* Constants */                                                     \
  X(8232D170, "Constants", "SetVertexShaderConstantF")                \
  X(8232D248, "Constants", "SetPixelShaderConstantF")                 \
  X(8232D320, "Constants", "SetVertexShaderConstantB")                \
  X(8232D380, "Constants", "SetPixelShaderConstantB")                 \
  X(8232D3E0, "Constants", "SetVertexShaderConstantI")                \
  X(8232D438, "Constants", "SetPixelShaderConstantI")                 \
  X(8234C9F8, "Constants", "GpuBeginShaderConstantF")                 \
  X(8234CA88, "Constants", "GpuLoadShaderConstantF")                  \
  /* Textures / Resources (CreateTexture & CreateRT_DS are custom) */ \
  X(823289B8, "Textures/Resources", "SetTexture")                     \
  X(82329450, "Textures/Resources", "D3DResource_AddRef")             \
  X(823294C8, "Textures/Resources", "D3DResource_Release")            \
  X(82329718, "Textures/Resources", "VB_Lock_82329718")               \
  X(82329768, "Textures/Resources", "VB_Lock_82329768")               \
  X(823297B8, "Textures/Resources", "VB_Unlock")                      \
  X(823298A8, "Textures/Resources", "IB_Lock")                        \
  X(823298F0, "Textures/Resources", "IB_Unlock")                      \
  /* StateBlocks */                                                   \
  X(823503B0, "StateBlocks", "StateBlock_Create")                     \
  X(82350428, "StateBlocks", "StateBlock_AddRef")                     \
  X(82350450, "StateBlocks", "StateBlock_Release")                    \
  X(823504C0, "StateBlocks", "StateBlock_Capture")                    \
  X(82350508, "StateBlocks", "StateBlock_Apply")                      \
  /* Tiling / ZPass (BeginTiling & EndTiling are custom) */           \
  X(823439F0, "Tiling/ZPass", "SetPredication")                       \
  X(823443B0, "Tiling/ZPass", "BeginZPass")                           \
  X(82344648, "Tiling/ZPass", "EndZPass")                             \
  /* Queries (CreateQuery is custom) */                               \
  X(82324058, "Queries", "Query_Release")                             \
  X(823242B8, "Queries", "Query_Issue")                               \
  X(82324568, "Queries", "Query_GetData")

// Custom-decoded APIs (each also gets a standard counter slot).
#define SSX_D3D_CUSTOM_APIS(X)                                        \
  X(823361E0, "Lifecycle", "Direct3D_CreateDevice")                   \
  X(8233D770, "Lifecycle", "Swap (via overrides.cpp)")                \
  X(82322EB8, "RT/DS/Clear/Resolve", "SetRenderTarget")               \
  X(823418A8, "RT/DS/Clear/Resolve", "Resolve")                       \
  X(82335488, "Draws", "DrawVertices")                                \
  X(823358A0, "Draws", "DrawIndexedVertices")                         \
  X(82334E60, "Draws", "DrawVerticesUP")                              \
  X(823353E8, "Draws", "DrawIndexedVerticesUP")                       \
  X(8232D9A8, "Shaders/Input", "CreateVertexShader")                  \
  X(8232D5C8, "Shaders/Input", "CreatePixelShader")                   \
  X(827D5EF8, "Shaders/Input", "D3DXCompileShader")                   \
  X(823285D0, "Textures/Resources", "CreateTexture")                  \
  X(823286F0, "Textures/Resources", "CreateRenderTarget_DepthStencil")\
  X(82343B60, "Tiling/ZPass", "BeginTiling")                          \
  X(82343ED8, "Tiling/ZPass", "EndTiling")                            \
  X(82323F70, "Queries", "CreateQuery")

// Split SetRenderState_* / SetSamplerState_* (and directly-called getters) in
// 0x82320748-0x82322880:
//   - All 61 externally-called funcs from d3d_catalog.txt + 0x82321EE0 (called
//     by EndTiling) = 62 direct-call entries in ssx_funcs.*.h
//   - Plus all 72 remaining state-setter functions (containing stores) in
//     0x82320748-0x82322880 that live in D3D's indirect dispatch table
//     (0x83886A50..), all verified in ssx_funcs.h & ssx_register.cpp.
#define SSX_D3D_SPLIT_STATE_DIRECT(X) \
  X(82320748) X(823207A8) X(823207E0) X(82320870) X(82320900) X(82320990) \
  X(82320A20) X(82320A90) X(82320B00) X(82320B70) X(82320E80) X(82320EC0) \
  X(82320EF0) X(82320F28) X(82320FA0) X(82320FD0) X(82321008) X(82321040) \
  X(82321140) X(82321160) X(82321200) X(82321248) X(82321258) X(82321268) \
  X(823213E8) X(82321408) X(82321418) X(82321430) X(82321438) X(82321538) \
  X(82321540) X(82321548) X(82321598) X(823215A8) X(823215F0) X(82321600) \
  X(82321648) X(82321D38) X(82321EE0) X(82321F48) X(82321F78) X(82321FA8) \
  X(82321FD8) X(82321FF8) X(82322008) X(82322028) X(823220F0) X(823221D0) \
  X(82322298) X(823223B0) X(82322470) X(823224D8) X(82322590) X(823225F0) \
  X(82322638) X(823226A8) X(823226B8) X(82322728) X(82322780) X(823227E0) \
  X(82322830) X(82322880)

#define SSX_D3D_SPLIT_STATE_TABLE(X) \
  X(82320778) X(82320C08) X(82320C40) X(82320C68) X(82320C98) X(82320D30) \
  X(82320DA0) X(82320DD8) X(82320E18) X(82320E50) X(82320F68) X(82321070) \
  X(823210A0) X(823210D8) X(82321110) X(82321180) X(823211A0) X(823211C0) \
  X(823211E0) X(82321270) X(82321318) X(82321338) X(823213D8) X(82321478) \
  X(823214B8) X(823214F8) X(82321658) X(82321678) X(823216A0) X(823216C8) \
  X(823216F0) X(82321718) X(82321740) X(82321768) X(82321788) X(823217A8) \
  X(823217D0) X(823217F8) X(82321820) X(82321848) X(82321870) X(82321898) \
  X(823219B8) X(82321A08) X(82321AA0) X(82321B38) X(82321BD0) X(82321C68) \
  X(82321C90) X(82321CA0) X(82321CC8) X(82321CD8) X(82321D10) X(82321D48) \
  X(82321D78) X(82321DA0) X(82321DD0) X(82321DF8) X(82321E28) X(82321E58) \
  X(82321E80) X(82321EB0) X(82322128) X(823222D0) X(82322370) X(823223C8) \
  X(823224E8) X(82322548) X(82322738) X(823227A8) X(823227F8) X(82322848)

// "Should never run" set: static analysis predicts 0 runtime hits.
#define SSX_D3D_NEVER_RUN_APIS(X)                                     \
  /* D3D Command Buffer APIs (0x823374A0-0x82339288) */               \
  X(823374A0, "CmdBuf_D3D", "CreateCommandBuffer")                    \
  X(82337550, "CmdBuf_D3D", "CreateGrowableCommandBuffer")            \
  X(823375D0, "CmdBuf_D3D", "BeginCommandBuffer")                     \
  X(82337B40, "CmdBuf_D3D", "EndCommandBuffer")                       \
  X(82337F78, "CmdBuf_D3D", "CmdBuf_GetSize")                         \
  X(823380D0, "CmdBuf_D3D", "RunCommandBuffer")                       \
  X(82338750, "CmdBuf_D3D", "CmdBuf_InsertMarker")                    \
  X(823387D8, "CmdBuf_D3D", "CmdBuf_Fixup_823387D8")                  \
  X(82338860, "CmdBuf_D3D", "CmdBuf_Fixup_82338860")                  \
  X(823388D0, "CmdBuf_D3D", "CmdBuf_Fixup_823388D0")                  \
  X(823388F8, "CmdBuf_D3D", "CmdBuf_Fixup_823388F8")                  \
  X(82338A18, "CmdBuf_D3D", "CmdBuf_Fixup_82338A18")                  \
  X(82338B60, "CmdBuf_D3D", "CmdBuf_Fixup_82338B60")                  \
  X(82338DF8, "CmdBuf_D3D", "CmdBuf_Fixup_82338DF8")                  \
  X(82338E80, "CmdBuf_D3D", "CmdBuf_Fixup_82338E80")                  \
  X(82338FD8, "CmdBuf_D3D", "CmdBuf_Fixup_82338FD8")                  \
  X(82338FE0, "CmdBuf_D3D", "CmdBuf_Fixup_82338FE0")                  \
  X(82338FE8, "CmdBuf_D3D", "CmdBuf_Fixup_82338FE8")                  \
  X(82339070, "CmdBuf_D3D", "CmdBuf_Fixup_82339070")                  \
  X(82339138, "CmdBuf_D3D", "CmdBuf_Fixup_82339138")                  \
  X(82339288, "CmdBuf_D3D", "CmdBuf_Fixup_82339288")                  \
  /* EA Command Buffer wrappers */                                    \
  X(82A8D6D0, "CmdBuf_EA", "EA_CmdBuf_Create")                        \
  X(82A8F070, "CmdBuf_EA", "EA_CmdBuf_Begin")                         \
  X(82A8F200, "CmdBuf_EA", "EA_CmdBuf_End")                           \
  X(82A8DAB8, "CmdBuf_EA", "EA_CmdBuf_Run")                           \
  /* Direct-PM4 EA funcs (unreferenced in static analysis) */         \
  X(82F4FD28, "DirectPM4_EA", "EA_DirectPM4_82F4FD28")                \
  X(82F4FF78, "DirectPM4_EA", "EA_DirectPM4_NOP_82F4FF78")            \
  X(82F602D8, "DirectPM4_EA", "EA_DirectPM4_PatchNOP_82F602D8")       \
  X(82F605A0, "DirectPM4_EA", "EA_DirectPM4_IB_82F605A0")             \
  X(82F605E8, "DirectPM4_EA", "EA_DirectPM4_IB_82F605E8")             \
  /* MemExport EA funcs (unreferenced in static analysis) */          \
  X(828D45D0, "MemExport_EA", "EA_MemExportStream")                   \
  X(828DDF78, "MemExport_EA", "EA_MemExportMesh")                     \
  X(828E5B38, "MemExport_EA", "EA_MemExport_4B00_Builder")            \
  /* Dead EA shader loaders (unreferenced in static analysis) */      \
  X(82F502B8, "DeadShader_EA", "EA_DeadShaderLoader_82F502B8")        \
  X(82F50300, "DeadShader_EA", "EA_DeadShaderLoader_82F50300")        \
  X(82F805E8, "DeadShader_EA", "EA_DeadShaderLoader_82F805E8")

// ============================================================================
// Slot Enumerations & Trace State
// ============================================================================

enum ApiSlot : size_t {
#define X_ENUM(ADDR, CAT, NAME) kApi_##ADDR,
  SSX_D3D_SIMPLE_APIS(X_ENUM)
  SSX_D3D_CUSTOM_APIS(X_ENUM)
#undef X_ENUM
  kApiCount
};

enum SplitStateSlot : size_t {
#define X_ENUM(ADDR) kState_##ADDR,
  SSX_D3D_SPLIT_STATE_DIRECT(X_ENUM)
  SSX_D3D_SPLIT_STATE_TABLE(X_ENUM)
#undef X_ENUM
  kSplitStateCount
};

enum NeverRunSlot : size_t {
#define X_ENUM(ADDR, CAT, NAME) kNever_##ADDR,
  SSX_D3D_NEVER_RUN_APIS(X_ENUM)
#undef X_ENUM
  kNeverRunCount
};

struct ApiMeta {
  uint32_t addr;
  const char* category;
  const char* name;
};

struct StateMeta {
  uint32_t addr;
  bool direct_caller;
};

constexpr std::array<ApiMeta, kApiCount> kApiMeta = {{
#define X_META(ADDR, CAT, NAME) {0x##ADDR##u, CAT, NAME},
    SSX_D3D_SIMPLE_APIS(X_META)
    SSX_D3D_CUSTOM_APIS(X_META)
#undef X_META
}};

constexpr std::array<StateMeta, kSplitStateCount> kStateMeta = {{
#define X_META_D(ADDR) {0x##ADDR##u, true},
#define X_META_T(ADDR) {0x##ADDR##u, false},
    SSX_D3D_SPLIT_STATE_DIRECT(X_META_D)
    SSX_D3D_SPLIT_STATE_TABLE(X_META_T)
#undef X_META_D
#undef X_META_T
}};

constexpr std::array<ApiMeta, kNeverRunCount> kNeverRunMeta = {{
#define X_META(ADDR, CAT, NAME) {0x##ADDR##u, CAT, NAME},
    SSX_D3D_NEVER_RUN_APIS(X_META)
#undef X_META
}};

struct CallCounter {
  std::atomic<uint64_t> cur_frame{0};
  uint64_t total = 0;
  uint64_t frames = 0;
  uint64_t max_per_frame = 0;
};

struct NeverRunRecord {
  std::atomic<uint64_t> count{0};
  std::atomic<bool> warned{false};
  std::array<uint32_t, 8> caller_lrs{};
  size_t num_lrs = 0;
};

struct TraceState {
  // Cached cvar flag for minimal overhead when disabled.
  std::atomic<bool> enabled{false};
  std::atomic<bool> ever_enabled{false};
  std::atomic<bool> shutdown_dumped{false};

  std::array<CallCounter, kApiCount> apis;
  std::array<CallCounter, kSplitStateCount> split_states;
  std::array<NeverRunRecord, kNeverRunCount> never_run;

  // Lock-free fast-path counters for tiny enum histograms (high call frequency).
  std::array<std::atomic<uint64_t>, 32> draw_prim_fast{};
  std::array<std::atomic<uint64_t>, 8> rt_index_fast{};
  std::atomic<uint64_t> rt_set_nonnull{0};
  std::atomic<uint64_t> rt_set_null{0};
  std::array<std::atomic<uint64_t>, 16> query_type_fast{};

  // Protected by data_mutex: bounded histograms, shader sets, never-run LRs, frame totals.
  std::mutex data_mutex;

  uint64_t total_frames = 0;
  std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point last_dump_time = start_time;

  // Out-of-range fallback histograms for tiny enums.
  BoundedHistogram<uint32_t> draw_prim_overflow;
  BoundedHistogram<uint32_t> rt_index_overflow;
  BoundedHistogram<uint32_t> query_type_overflow;

  // Resolve (0x823418A8) histograms.
  BoundedHistogram<uint32_t> resolve_flags;
  BoundedHistogram<int> resolve_exp_bias;
  BoundedHistogram<uint32_t> resolve_dest_level;
  BoundedHistogram<uint32_t> resolve_dest_slice;
  BoundedHistogram<std::string> resolve_dest_tex;
  BoundedHistogram<uint32_t> resolve_caller_lr;
  uint64_t resolve_with_params = 0;

  // EndTiling (0x82343ED8) resolve histograms (calls 0x823407C8 directly).
  BoundedHistogram<uint32_t> endtiling_flags;
  BoundedHistogram<int> endtiling_exp_bias;
  BoundedHistogram<std::string> endtiling_dest_tex;

  // CreateTexture (0x823285D0) histograms.
  BoundedHistogram<uint32_t> createtex_format;
  BoundedHistogram<std::string> createtex_dims;
  BoundedHistogram<uint32_t> createtex_usage;

  // CreateRenderTarget / CreateDepthStencilSurface (0x823286F0) histograms.
  BoundedHistogram<uint32_t> creatert_format;
  BoundedHistogram<std::string> creatert_dims_msaa;
  BoundedHistogram<uint32_t> creatert_msaa;
  uint64_t creatert_with_params = 0;

  // BeginTiling (0x82343B60) histograms.
  BoundedHistogram<uint32_t> begintiling_flags;
  BoundedHistogram<std::string> begintiling_rects;

  // D3DXCompileShader (0x827D5EF8) caller LRs.
  BoundedHistogram<uint32_t> d3dx_compile_lrs;

  // Shader creation stats (CreateVertexShader / CreatePixelShader).
  ShaderBlobStats vs_stats;
  ShaderBlobStats ps_stats;
};

TraceState& State() {
  static TraceState s;
  return s;
}

inline bool TraceEnabled() noexcept {
  return State().enabled.load(std::memory_order_relaxed);
}

inline void RefreshEnabledFromCvar() noexcept {
  bool on = REXCVAR_GET(ssx_d3d_trace);
  auto& st = State();
  st.enabled.store(on, std::memory_order_relaxed);
  if (on) {
    st.ever_enabled.store(true, std::memory_order_relaxed);
  }
}

inline void CountApi(ApiSlot slot) noexcept {
  State().apis[slot].cur_frame.fetch_add(1, std::memory_order_relaxed);
}

inline void CountSplitState(SplitStateSlot slot) noexcept {
  State().split_states[slot].cur_frame.fetch_add(1, std::memory_order_relaxed);
}

void RecordNeverRun(NeverRunSlot slot, uint32_t caller_lr) {
  auto& st = State();
  auto& rec = st.never_run[slot];
  rec.count.fetch_add(1, std::memory_order_relaxed);

  if (!rec.warned.exchange(true, std::memory_order_relaxed)) {
    const auto& meta = kNeverRunMeta[slot];
    REXLOG_WARN("SSX D3D trace: unexpected call to {} (0x{:08X}) from LR=0x{:08X}", meta.name,
                meta.addr, caller_lr);
  }

  std::lock_guard lock(st.data_mutex);
  if (rec.num_lrs < rec.caller_lrs.size()) {
    for (size_t i = 0; i < rec.num_lrs; ++i) {
      if (rec.caller_lrs[i] == caller_lr) {
        return;
      }
    }
    rec.caller_lrs[rec.num_lrs++] = caller_lr;
  }
}

void RecordDrawPrim(ApiSlot slot, uint32_t prim_type) {
  auto& st = State();
  st.apis[slot].cur_frame.fetch_add(1, std::memory_order_relaxed);
  if (prim_type < st.draw_prim_fast.size()) {
    st.draw_prim_fast[prim_type].fetch_add(1, std::memory_order_relaxed);
  } else {
    std::lock_guard lock(st.data_mutex);
    st.draw_prim_overflow.Add(prim_type);
  }
}

void RecordShaderCreate(ApiSlot slot, ShaderBlobStats& out, uint8_t* base, uint32_t func_addr,
                        uint32_t caller_lr) {
  auto& st = State();
  st.apis[slot].cur_frame.fetch_add(1, std::memory_order_relaxed);

  bool valid = false;
  uint32_t ucode_size = 0;
  uint64_t hash = 0;
  if (IsPlausibleGuestAddr(func_addr)) {
    // Verified from sub_8232D9A8 / sub_8232D5C8:
    //   +0: flags, +4: ucode_offset (bytes from func_addr), +8: ucode_size (bytes)
    const uint32_t ucode_offset = LoadGuestU32(base, func_addr + 4);
    ucode_size = LoadGuestU32(base, func_addr + 8);
    constexpr uint32_t kMaxReasonableBytes = 1u << 20;  // 1 MiB safety cap
    if (ucode_offset > 0 && ucode_offset < kMaxReasonableBytes && ucode_size > 0 &&
        ucode_size <= kMaxReasonableBytes && IsPlausibleGuestAddr(func_addr + ucode_offset)) {
      hash = HashGuestBytes(base, func_addr + ucode_offset, ucode_size);
      valid = true;
    }
  }

  std::lock_guard lock(st.data_mutex);
  ++out.calls;
  out.caller_lrs.Add(caller_lr);
  if (valid) {
    out.distinct_hashes.insert(hash);
    out.min_ucode_bytes = std::min(out.min_ucode_bytes, ucode_size);
    out.max_ucode_bytes = std::max(out.max_ucode_bytes, ucode_size);
    out.total_ucode_bytes += ucode_size;
  } else {
    ++out.bad_header_calls;
  }
}

// ============================================================================
// Report Output (ssx_d3d_trace.txt next to executable)
// ============================================================================

std::filesystem::path GetTraceOutputPath() {
#ifdef _WIN32
  wchar_t exe_path[MAX_PATH]{};
  DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    return std::filesystem::path(exe_path).parent_path() / L"ssx_d3d_trace.txt";
  }
#elif defined(__APPLE__)
  char buf[4096]{};
  uint32_t size = sizeof(buf);
  if (_NSGetExecutablePath(buf, &size) == 0) {
    return std::filesystem::path(buf).parent_path() / "ssx_d3d_trace.txt";
  }
#else
  char buf[4096]{};
  ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len > 0) {
    buf[len] = '\0';
    return std::filesystem::path(buf).parent_path() / "ssx_d3d_trace.txt";
  }
#endif
  return std::filesystem::path("ssx_d3d_trace.txt");
}

FILE* OpenTraceFileForWrite(const std::filesystem::path& path) {
#ifdef _WIN32
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"w") != 0) {
    return nullptr;
  }
  return f;
#else
  return std::fopen(path.c_str(), "w");
#endif
}

template <typename Key, typename Formatter>
void PrintHistogram(FILE* f, const char* title, const BoundedHistogram<Key>& hist,
                    Formatter&& fmt_key) {
  std::fprintf(f, "  %s (distinct=%zu%s):\n", title, hist.counts.size(),
               hist.overflow_calls ? ", CAPPED AT 64" : "");
  if (hist.counts.empty()) {
    std::fprintf(f, "    (none)\n");
    return;
  }
  std::vector<std::pair<Key, uint64_t>> items(hist.counts.begin(), hist.counts.end());
  std::sort(items.begin(), items.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  for (const auto& [k, cnt] : items) {
    std::string label = fmt_key(k);
    std::fprintf(f, "    %12" PRIu64 "  %s\n", cnt, label.c_str());
  }
  if (hist.overflow_calls > 0) {
    std::fprintf(f, "    %12" PRIu64 "  <overflow beyond %zu distinct values>\n",
                 hist.overflow_calls, kMaxHistogramEntries);
  }
}

void FoldFrameCountersLocked(TraceState& st, bool count_as_frame) {
  for (auto& c : st.apis) {
    uint64_t n = c.cur_frame.exchange(0, std::memory_order_relaxed);
    if (n > 0) {
      c.total += n;
      if (count_as_frame) {
        c.frames += 1;
      }
      if (n > c.max_per_frame) {
        c.max_per_frame = n;
      }
    }
  }
  for (auto& c : st.split_states) {
    uint64_t n = c.cur_frame.exchange(0, std::memory_order_relaxed);
    if (n > 0) {
      c.total += n;
      if (count_as_frame) {
        c.frames += 1;
      }
      if (n > c.max_per_frame) {
        c.max_per_frame = n;
      }
    }
  }
}

void DumpTraceReportLocked(TraceState& st, const char* reason) {
  const auto path = GetTraceOutputPath();
  FILE* f = OpenTraceFileForWrite(path);
  if (!f) {
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  const double elapsed_s = std::chrono::duration<double>(now - st.start_time).count();

  std::time_t wall = std::time(nullptr);
  std::tm local_tm{};
#ifdef _WIN32
  localtime_s(&local_tm, &wall);
#else
  localtime_r(&wall, &local_tm);
#endif
  char time_buf[64]{};
  std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &local_tm);

  std::fprintf(f, "========================================================================\n");
  std::fprintf(f, "SSX (2012) Runtime D3D9 Call Trace (%s)\n", reason);
  std::fprintf(f, "Timestamp: %s | Elapsed: %.1f s | Frames (Swaps): %" PRIu64 "\n", time_buf,
               elapsed_s, st.total_frames);
  std::fprintf(f, "========================================================================\n\n");

  // --------------------------------------------------------------------------
  // Section 1: "Should never run" verification
  // --------------------------------------------------------------------------
  std::fprintf(f, "=== 1. SHOULD-NEVER-RUN PATHS (static dead-code audit) ===\n");
  uint64_t total_unexpected = 0;
  for (size_t i = 0; i < kNeverRunCount; ++i) {
    total_unexpected += st.never_run[i].count.load(std::memory_order_relaxed);
  }
  if (total_unexpected == 0) {
    std::fprintf(f, "  CLEAN: 0 hits across all %zu monitored dead/unused paths.\n\n",
                 kNeverRunCount);
  } else {
    std::fprintf(f, "  WARNING: %" PRIu64 " TOTAL UNEXPECTED HITS!\n", total_unexpected);
    for (size_t i = 0; i < kNeverRunCount; ++i) {
      uint64_t cnt = st.never_run[i].count.load(std::memory_order_relaxed);
      if (cnt == 0) {
        continue;
      }
      const auto& meta = kNeverRunMeta[i];
      std::fprintf(f, "  0x%08X  %-14s  %-30s  hits=%" PRIu64 "  LRs=[", meta.addr, meta.category,
                   meta.name, cnt);
      for (size_t j = 0; j < st.never_run[i].num_lrs; ++j) {
        std::fprintf(f, "%s0x%08X", j ? ", " : "", st.never_run[i].caller_lrs[j]);
      }
      std::fprintf(f, "]\n");
    }
    std::fprintf(f, "\n");
  }

  // --------------------------------------------------------------------------
  // Section 2: Identified D3D9 API Call Counts
  // --------------------------------------------------------------------------
  std::fprintf(f, "=== 2. D3D9 API CALL COUNTS ===\n");
  std::fprintf(f, "  %-10s  %-20s  %-32s  %12s  %8s  %10s\n", "Address", "Category", "API", "Total",
               "Frames", "Max/Frame");
  std::fprintf(f, "  %-10s  %-20s  %-32s  %12s  %8s  %10s\n", "----------", "--------------------",
               "--------------------------------", "------------", "--------", "----------");
  for (size_t i = 0; i < kApiCount; ++i) {
    const auto& meta = kApiMeta[i];
    const auto& c = st.apis[i];
    uint64_t pending = c.cur_frame.load(std::memory_order_relaxed);
    uint64_t total = c.total + pending;
    uint64_t max_pf = std::max(c.max_per_frame, pending);
    std::fprintf(f, "  0x%08X  %-20s  %-32s  %12" PRIu64 "  %8" PRIu64 "  %10" PRIu64 "\n",
                 meta.addr, meta.category, meta.name, total, c.frames, max_pf);
  }
  std::fprintf(f, "\n");

  // --------------------------------------------------------------------------
  // Section 3: Split SetRenderState_* / SetSamplerState_* (0x82320748-0x82322880)
  // --------------------------------------------------------------------------
  std::fprintf(f, "=== 3. SPLIT RENDER/SAMPLER STATE SETTERS (0x82320748-0x82322880) ===\n");
  std::vector<size_t> active_states;
  size_t zero_direct = 0;
  size_t zero_table = 0;
  for (size_t i = 0; i < kSplitStateCount; ++i) {
    uint64_t total = st.split_states[i].total +
                     st.split_states[i].cur_frame.load(std::memory_order_relaxed);
    if (total > 0) {
      active_states.push_back(i);
    } else if (kStateMeta[i].direct_caller) {
      ++zero_direct;
    } else {
      ++zero_table;
    }
  }
  std::sort(active_states.begin(), active_states.end(), [&](size_t a, size_t b) {
    uint64_t ta = st.split_states[a].total +
                  st.split_states[a].cur_frame.load(std::memory_order_relaxed);
    uint64_t tb = st.split_states[b].total +
                  st.split_states[b].cur_frame.load(std::memory_order_relaxed);
    return ta > tb;
  });
  std::fprintf(f, "  Hooked: %zu total (62 direct-call, 72 table-only setters) | Hit: %zu | "
                  "Zero-hit: %zu direct, %zu table-only\n",
               kSplitStateCount, active_states.size(), zero_direct, zero_table);
  std::fprintf(f, "  %-10s  %-10s  %12s  %8s  %10s\n", "Address", "Origin", "Total", "Frames",
               "Max/Frame");
  for (size_t idx : active_states) {
    const auto& c = st.split_states[idx];
    uint64_t pending = c.cur_frame.load(std::memory_order_relaxed);
    uint64_t total = c.total + pending;
    uint64_t max_pf = std::max(c.max_per_frame, pending);
    std::fprintf(f, "  0x%08X  %-10s  %12" PRIu64 "  %8" PRIu64 "  %10" PRIu64 "\n",
                 kStateMeta[idx].addr, kStateMeta[idx].direct_caller ? "direct" : "table", total,
                 c.frames, max_pf);
  }
  std::fprintf(f, "\n");

  // --------------------------------------------------------------------------
  // Section 4: Shaders (VS / PS microcode blobs & D3DXCompileShader)
  // --------------------------------------------------------------------------
  std::fprintf(f, "=== 4. SHADERS ===\n");
  auto print_shader_stats = [&](const char* label, const ShaderBlobStats& s) {
    double avg = (s.calls > s.bad_header_calls)
                     ? double(s.total_ucode_bytes) / double(s.calls - s.bad_header_calls)
                     : 0.0;
    std::fprintf(f, "  %s: calls=%" PRIu64 ", distinct_microcode_blobs=%zu, "
                    "ucode_bytes(min=%u, max=%u, avg=%.1f), bad_header=%" PRIu64 "\n",
                 label, s.calls, s.distinct_hashes.size(),
                 s.min_ucode_bytes == UINT32_MAX ? 0u : s.min_ucode_bytes, s.max_ucode_bytes, avg,
                 s.bad_header_calls);
    PrintHistogram(f, "Caller LRs", s.caller_lrs, [](uint32_t lr) {
      char b[32];
      std::snprintf(b, sizeof(b), "0x%08X", lr);
      return std::string(b);
    });
  };
  print_shader_stats("CreateVertexShader (0x8232D9A8)", st.vs_stats);
  print_shader_stats("CreatePixelShader  (0x8232D5C8)", st.ps_stats);
  PrintHistogram(f, "D3DXCompileShader (0x827D5EF8) Caller LRs", st.d3dx_compile_lrs,
                 [](uint32_t lr) {
                   char b[32];
                   std::snprintf(b, sizeof(b), "0x%08X", lr);
                   return std::string(b);
                 });
  std::fprintf(f, "\n");

  // --------------------------------------------------------------------------
  // Section 5: Argument Histograms
  // --------------------------------------------------------------------------
  std::fprintf(f, "=== 5. ARGUMENT HISTOGRAMS ===\n\n");

  // 5a. Resolve (0x823418A8)
  std::fprintf(f, "[Resolve 0x823418A8] (pParameters != NULL: %" PRIu64 ")\n",
               st.resolve_with_params);
  PrintHistogram(f, "Flags (r4)", st.resolve_flags, [](uint32_t fl) {
    uint32_t src = fl & 7u;
    uint32_t samp = (fl >> 4) & 7u;
    int exp = SignExtend6((fl >> 26) & 0x3Fu);
    char b[128];
    std::snprintf(b, sizeof(b),
                  "0x%08X (src=%u%s samp=%u expBias=%d clearC=%u clearDS=%u allFrag=%u)", fl, src,
                  src == 4 ? "(DS)" : "(RT)", samp, exp, (fl >> 14) & 1u, (fl >> 15) & 1u,
                  (fl >> 13) & 1u);
    return std::string(b);
  });
  PrintHistogram(f, "ExpBias ((Flags>>26)&0x3F signed)", st.resolve_exp_bias, [](int e) {
    char b[32];
    std::snprintf(b, sizeof(b), "%d", e);
    return std::string(b);
  });
  PrintHistogram(f, "DestTexture (r6 header)", st.resolve_dest_tex,
                 [](const std::string& s) { return s; });
  PrintHistogram(f, "DestLevel (r8)", st.resolve_dest_level, [](uint32_t lv) {
    char b[32];
    std::snprintf(b, sizeof(b), "%u", lv);
    return std::string(b);
  });
  PrintHistogram(f, "DestSliceOrFace (r9)", st.resolve_dest_slice, [](uint32_t sl) {
    char b[32];
    std::snprintf(b, sizeof(b), "%u", sl);
    return std::string(b);
  });
  PrintHistogram(f, "Caller LR", st.resolve_caller_lr, [](uint32_t lr) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%08X", lr);
    return std::string(b);
  });
  std::fprintf(f, "\n");

  // 5b. EndTiling (0x82343ED8)
  std::fprintf(f, "[EndTiling 0x82343ED8 (internal Resolve via 0x823407C8)]\n");
  PrintHistogram(f, "ResolveFlags (r4)", st.endtiling_flags, [](uint32_t fl) {
    int exp = SignExtend6((fl >> 26) & 0x3Fu);
    char b[96];
    std::snprintf(b, sizeof(b), "0x%08X (src=%u samp=%u expBias=%d)", fl, fl & 7u, (fl >> 4) & 7u,
                  exp);
    return std::string(b);
  });
  PrintHistogram(f, "ExpBias", st.endtiling_exp_bias, [](int e) {
    char b[32];
    std::snprintf(b, sizeof(b), "%d", e);
    return std::string(b);
  });
  PrintHistogram(f, "DestTexture (r6 header)", st.endtiling_dest_tex,
                 [](const std::string& s) { return s; });
  std::fprintf(f, "\n");

  // 5c. CreateTexture (0x823285D0)
  std::fprintf(f, "[CreateTexture 0x823285D0]\n");
  PrintHistogram(f, "Format (r8)", st.createtex_format, [](uint32_t fmt) {
    char b[96];
    std::snprintf(b, sizeof(b), "0x%08X (base=%u:%s tiled=%u)", fmt, fmt & 0x3Fu,
                  TextureFormatName(fmt & 0x3Fu), (fmt >> 8) & 1u);
    return std::string(b);
  });
  PrintHistogram(f, "Type/Dims/Levels (r10,r3,r4,r5,r6)", st.createtex_dims,
                 [](const std::string& s) { return s; });
  PrintHistogram(f, "Usage (r7)", st.createtex_usage, [](uint32_t u) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%08X", u);
    return std::string(b);
  });
  std::fprintf(f, "\n");

  // 5d. CreateRenderTarget / CreateDepthStencilSurface (0x823286F0)
  std::fprintf(f, "[CreateRenderTarget / CreateDepthStencilSurface 0x823286F0] "
                  "(pParameters != NULL: %" PRIu64 ")\n",
               st.creatert_with_params);
  PrintHistogram(f, "Format (r5)", st.creatert_format, [](uint32_t fmt) {
    char b[96];
    std::snprintf(b, sizeof(b), "0x%08X (base=%u:%s)", fmt, fmt & 0x3Fu,
                  TextureFormatName(fmt & 0x3Fu));
    return std::string(b);
  });
  PrintHistogram(f, "Dims + MSAA (r3,r4,r6)", st.creatert_dims_msaa,
                 [](const std::string& s) { return s; });
  PrintHistogram(f, "MultiSampleType (r6)", st.creatert_msaa, [](uint32_t m) {
    char b[32];
    std::snprintf(b, sizeof(b), "%u (%s)", m, MsaaName(m));
    return std::string(b);
  });
  std::fprintf(f, "\n");

  // 5e. BeginTiling (0x82343B60)
  std::fprintf(f, "[BeginTiling 0x82343B60]\n");
  PrintHistogram(f, "Flags (r4)", st.begintiling_flags, [](uint32_t fl) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%08X", fl);
    return std::string(b);
  });
  PrintHistogram(f, "TileCount & Rects (r5, r6)", st.begintiling_rects,
                 [](const std::string& s) { return s; });
  std::fprintf(f, "\n");

  // 5f. Draw* PrimitiveType (r4)
  std::fprintf(f, "[Draw* PrimitiveType (r4 across all Draw* APIs)]\n");
  {
    BoundedHistogram<uint32_t> merged = st.draw_prim_overflow;
    for (uint32_t i = 0; i < st.draw_prim_fast.size(); ++i) {
      uint64_t n = st.draw_prim_fast[i].load(std::memory_order_relaxed);
      if (n > 0) {
        merged.counts[i] += n;
      }
    }
    PrintHistogram(f, "PrimitiveType", merged, [](uint32_t pt) {
      char b[64];
      std::snprintf(b, sizeof(b), "%u (%s)", pt, PrimitiveTypeName(pt));
      return std::string(b);
    });
  }
  std::fprintf(f, "\n");

  // 5g. SetRenderTarget Index (r4)
  std::fprintf(f, "[SetRenderTarget 0x82322EB8] (non-null=%" PRIu64 ", null=%" PRIu64 ")\n",
               st.rt_set_nonnull.load(std::memory_order_relaxed),
               st.rt_set_null.load(std::memory_order_relaxed));
  {
    BoundedHistogram<uint32_t> merged = st.rt_index_overflow;
    for (uint32_t i = 0; i < st.rt_index_fast.size(); ++i) {
      uint64_t n = st.rt_index_fast[i].load(std::memory_order_relaxed);
      if (n > 0) {
        merged.counts[i] += n;
      }
    }
    PrintHistogram(f, "RenderTargetIndex (r4)", merged, [](uint32_t idx) {
      char b[32];
      std::snprintf(b, sizeof(b), "RT[%u]", idx);
      return std::string(b);
    });
  }
  std::fprintf(f, "\n");

  // 5h. CreateQuery Type (r4)
  std::fprintf(f, "[CreateQuery 0x82323F70]\n");
  {
    BoundedHistogram<uint32_t> merged = st.query_type_overflow;
    for (uint32_t i = 0; i < st.query_type_fast.size(); ++i) {
      uint64_t n = st.query_type_fast[i].load(std::memory_order_relaxed);
      if (n > 0) {
        merged.counts[i] += n;
      }
    }
    PrintHistogram(f, "D3DQUERYTYPE (r4)", merged, [](uint32_t qt) {
      char b[48];
      std::snprintf(b, sizeof(b), "%u (%s)", qt, QueryTypeName(qt));
      return std::string(b);
    });
  }

  std::fclose(f);
}

// Backup exit dumper in case the process exits via std::exit without OnShutdown().
struct TraceExitGuard {
  ~TraceExitGuard() { ssx::D3dTraceShutdown(); }
} g_trace_exit_guard;

}  // namespace

// ============================================================================
// Public Control Functions
// ============================================================================

namespace ssx {

void D3dTraceInit() {
  RefreshEnabledFromCvar();
  if (TraceEnabled()) {
    auto& st = State();
    {
      std::lock_guard lock(st.data_mutex);
      st.start_time = std::chrono::steady_clock::now();
      st.last_dump_time = st.start_time;
    }
    REXLOG_INFO("SSX D3D9 runtime trace enabled; writing every 10 s and at exit to {}",
                GetTraceOutputPath().string());
  }
}

void D3dTraceOnPresent() {
  RefreshEnabledFromCvar();
  if (!TraceEnabled()) [[likely]] {
    return;
  }

  auto& st = State();
  st.apis[kApi_8233D770].cur_frame.fetch_add(1, std::memory_order_relaxed);

  std::lock_guard lock(st.data_mutex);
  st.total_frames += 1;
  FoldFrameCountersLocked(st, /*count_as_frame=*/true);

  const auto now = std::chrono::steady_clock::now();
  if (std::chrono::duration<double>(now - st.last_dump_time).count() >= 10.0) {
    DumpTraceReportLocked(st, "periodic 10s snapshot");
    st.last_dump_time = now;
  }
}

void D3dTraceShutdown() {
  auto& st = State();
  if (!st.ever_enabled.load(std::memory_order_relaxed)) {
    return;
  }
  if (st.shutdown_dumped.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  std::lock_guard lock(st.data_mutex);
  FoldFrameCountersLocked(st, /*count_as_frame=*/false);
  DumpTraceReportLocked(st, "exit final");
}

}  // namespace ssx

// ============================================================================
// Guest Hooks: Simple Counter APIs
// ============================================================================

#define DEFINE_SIMPLE_API_HOOK(ADDR, CAT, NAME) \
  REX_EXTERN(__imp__sub_##ADDR);                \
  REX_HOOK_RAW(sub_##ADDR) {                    \
    if (TraceEnabled()) [[unlikely]] {          \
      CountApi(kApi_##ADDR);                    \
    }                                           \
    __imp__sub_##ADDR(ctx, base);               \
  }

SSX_D3D_SIMPLE_APIS(DEFINE_SIMPLE_API_HOOK)
#undef DEFINE_SIMPLE_API_HOOK

// ============================================================================
// Guest Hooks: Split Render / Sampler State Setters (0x82320748-0x82322880)
// ============================================================================

#define DEFINE_SPLIT_STATE_HOOK(ADDR)  \
  REX_EXTERN(__imp__sub_##ADDR);       \
  REX_HOOK_RAW(sub_##ADDR) {           \
    if (TraceEnabled()) [[unlikely]] { \
      CountSplitState(kState_##ADDR);  \
    }                                  \
    __imp__sub_##ADDR(ctx, base);      \
  }

SSX_D3D_SPLIT_STATE_DIRECT(DEFINE_SPLIT_STATE_HOOK)
SSX_D3D_SPLIT_STATE_TABLE(DEFINE_SPLIT_STATE_HOOK)
#undef DEFINE_SPLIT_STATE_HOOK

// ============================================================================
// Guest Hooks: "Should Never Run" Dead / Unused Paths
// ============================================================================

#define DEFINE_NEVER_RUN_HOOK(ADDR, CAT, NAME)                              \
  REX_EXTERN(__imp__sub_##ADDR);                                            \
  REX_HOOK_RAW(sub_##ADDR) {                                                \
    if (TraceEnabled()) [[unlikely]] {                                      \
      RecordNeverRun(kNever_##ADDR, static_cast<uint32_t>(ctx.lr));         \
    }                                                                       \
    __imp__sub_##ADDR(ctx, base);                                           \
  }

SSX_D3D_NEVER_RUN_APIS(DEFINE_NEVER_RUN_HOOK)
#undef DEFINE_NEVER_RUN_HOOK

// ============================================================================
// Guest Hooks: Custom Decoded APIs
// ============================================================================

// Direct3D_CreateDevice (0x823361E0): also re-syncs cvar in case guest starts
// before OnPostSetup or cvar was changed late.
REX_EXTERN(__imp__sub_823361E0);
REX_HOOK_RAW(sub_823361E0) {
  RefreshEnabledFromCvar();
  if (TraceEnabled()) [[unlikely]] {
    CountApi(kApi_823361E0);
  }
  __imp__sub_823361E0(ctx, base);
}

// SetRenderTarget (0x82322EB8): r3=pDevice, r4=RenderTargetIndex, r5=pRenderTarget
REX_EXTERN(__imp__sub_82322EB8);
REX_HOOK_RAW(sub_82322EB8) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_82322EB8].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t idx = ctx.r4.u32;
    if (ctx.r5.u32 != 0) {
      st.rt_set_nonnull.fetch_add(1, std::memory_order_relaxed);
    } else {
      st.rt_set_null.fetch_add(1, std::memory_order_relaxed);
    }
    if (idx < st.rt_index_fast.size()) {
      st.rt_index_fast[idx].fetch_add(1, std::memory_order_relaxed);
    } else {
      std::lock_guard lock(st.data_mutex);
      st.rt_index_overflow.Add(idx);
    }
  }
  __imp__sub_82322EB8(ctx, base);
}

// Resolve (0x823418A8):
//   r3=pDevice, r4=Flags, r5=pSourceRect, r6=pDestTexture, r7=pDestPoint,
//   r8=DestLevel, r9=DestSliceOrFace, r10=pClearColor, f1=ClearZ,
//   stack[r1+92]=ClearStencil, stack[r1+100]=pParameters
REX_EXTERN(__imp__sub_823418A8);
REX_HOOK_RAW(sub_823418A8) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_823418A8].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t flags = ctx.r4.u32;
    const uint32_t dest_tex = ctx.r6.u32;
    const uint32_t dest_level = ctx.r8.u32;
    const uint32_t dest_slice = ctx.r9.u32;
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);
    const int exp_bias = SignExtend6((flags >> 26) & 0x3Fu);
    std::string tex_desc = DescribeDestTexture(base, dest_tex);
    uint32_t params_ptr = 0;
    if (IsPlausibleGuestAddr(ctx.r1.u32 + 100u)) {
      params_ptr = LoadGuestU32(base, ctx.r1.u32 + 100u);
    }

    std::lock_guard lock(st.data_mutex);
    st.resolve_flags.Add(flags);
    st.resolve_exp_bias.Add(exp_bias);
    st.resolve_dest_level.Add(dest_level);
    st.resolve_dest_slice.Add(dest_slice);
    st.resolve_dest_tex.Add(tex_desc);
    st.resolve_caller_lr.Add(lr);
    if (params_ptr != 0) {
      ++st.resolve_with_params;
    }
  }
  __imp__sub_823418A8(ctx, base);
}

// DrawVertices (0x82335488): r3=pDevice, r4=PrimitiveType
REX_EXTERN(__imp__sub_82335488);
REX_HOOK_RAW(sub_82335488) {
  if (TraceEnabled()) [[unlikely]] {
    RecordDrawPrim(kApi_82335488, ctx.r4.u32);
  }
  __imp__sub_82335488(ctx, base);
}

// DrawIndexedVertices (0x823358A0): r3=pDevice, r4=PrimitiveType
REX_EXTERN(__imp__sub_823358A0);
REX_HOOK_RAW(sub_823358A0) {
  if (TraceEnabled()) [[unlikely]] {
    RecordDrawPrim(kApi_823358A0, ctx.r4.u32);
  }
  __imp__sub_823358A0(ctx, base);
}

// DrawVerticesUP (0x82334E60): r3=pDevice, r4=PrimitiveType
REX_EXTERN(__imp__sub_82334E60);
REX_HOOK_RAW(sub_82334E60) {
  if (TraceEnabled()) [[unlikely]] {
    RecordDrawPrim(kApi_82334E60, ctx.r4.u32);
  }
  __imp__sub_82334E60(ctx, base);
}

// DrawIndexedVerticesUP (0x823353E8): r3=pDevice, r4=PrimitiveType
REX_EXTERN(__imp__sub_823353E8);
REX_HOOK_RAW(sub_823353E8) {
  if (TraceEnabled()) [[unlikely]] {
    RecordDrawPrim(kApi_823353E8, ctx.r4.u32);
  }
  __imp__sub_823353E8(ctx, base);
}

// CreateVertexShader (0x8232D9A8): r3=pFunction (X360 compiled shader container)
REX_EXTERN(__imp__sub_8232D9A8);
REX_HOOK_RAW(sub_8232D9A8) {
  if (TraceEnabled()) [[unlikely]] {
    RecordShaderCreate(kApi_8232D9A8, State().vs_stats, base, ctx.r3.u32,
                       static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8232D9A8(ctx, base);
}

// CreatePixelShader (0x8232D5C8): r3=pFunction (X360 compiled shader container)
REX_EXTERN(__imp__sub_8232D5C8);
REX_HOOK_RAW(sub_8232D5C8) {
  if (TraceEnabled()) [[unlikely]] {
    RecordShaderCreate(kApi_8232D5C8, State().ps_stats, base, ctx.r3.u32,
                       static_cast<uint32_t>(ctx.lr));
  }
  __imp__sub_8232D5C8(ctx, base);
}

// D3DXCompileShader (0x827D5EF8)
REX_EXTERN(__imp__sub_827D5EF8);
REX_HOOK_RAW(sub_827D5EF8) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_827D5EF8].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);
    std::lock_guard lock(st.data_mutex);
    st.d3dx_compile_lrs.Add(lr);
  }
  __imp__sub_827D5EF8(ctx, base);
}

// CreateTexture (0x823285D0):
//   Verified from lifted code (no pDevice arg; LTCG flattened helper):
//   r3=Width, r4=Height, r5=Depth, r6=Levels, r7=Usage, r8=Format, r9=Pool, r10=ResourceType
REX_EXTERN(__imp__sub_823285D0);
REX_HOOK_RAW(sub_823285D0) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_823285D0].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t w = ctx.r3.u32;
    const uint32_t h = ctx.r4.u32;
    const uint32_t d = ctx.r5.u32;
    const uint32_t levels = ctx.r6.u32;
    const uint32_t usage = ctx.r7.u32;
    const uint32_t fmt = ctx.r8.u32;
    const uint32_t rtype = ctx.r10.u32;

    char buf[96];
    if (rtype == 17 || rtype == 19 || d > 1) {
      std::snprintf(buf, sizeof(buf), "%s(%u) %ux%ux%u levels=%u", ResourceTypeName(rtype), rtype,
                    w, h, d, levels);
    } else {
      std::snprintf(buf, sizeof(buf), "%s(%u) %ux%u levels=%u", ResourceTypeName(rtype), rtype, w,
                    h, levels);
    }

    std::lock_guard lock(st.data_mutex);
    st.createtex_format.Add(fmt);
    st.createtex_dims.Add(std::string(buf));
    st.createtex_usage.Add(usage);
  }
  __imp__sub_823285D0(ctx, base);
}

// CreateRenderTarget / CreateDepthStencilSurface (0x823286F0):
//   Verified from lifted code (no pDevice arg):
//   r3=Width, r4=Height, r5=Format, r6=MultiSampleType, r7=pParameters
REX_EXTERN(__imp__sub_823286F0);
REX_HOOK_RAW(sub_823286F0) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_823286F0].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t w = ctx.r3.u32;
    const uint32_t h = ctx.r4.u32;
    const uint32_t fmt = ctx.r5.u32;
    const uint32_t msaa = ctx.r6.u32;
    const uint32_t params = ctx.r7.u32;

    char buf[96];
    std::snprintf(buf, sizeof(buf), "%ux%u MSAA=%s fmt=%u(%s)", w, h, MsaaName(msaa), fmt & 0x3Fu,
                  TextureFormatName(fmt & 0x3Fu));

    std::lock_guard lock(st.data_mutex);
    st.creatert_format.Add(fmt);
    st.creatert_dims_msaa.Add(std::string(buf));
    st.creatert_msaa.Add(msaa);
    if (params != 0) {
      ++st.creatert_with_params;
    }
  }
  __imp__sub_823286F0(ctx, base);
}

// BeginTiling (0x82343B60):
//   r3=pDevice, r4=Flags, r5=Count, r6=pTileRects (array of {x1,y1,x2,y2} u32),
//   r7=pClearColor, f1=ClearZ, r9=ClearStencil
REX_EXTERN(__imp__sub_82343B60);
REX_HOOK_RAW(sub_82343B60) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_82343B60].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t flags = ctx.r4.u32;
    const uint32_t count = ctx.r5.u32;
    const uint32_t rects_ptr = ctx.r6.u32;

    std::string desc = "count=" + std::to_string(count);
    if (count > 0 && IsPlausibleGuestAddr(rects_ptr)) {
      const uint32_t capped = std::min(count, 16u);
      desc += " [";
      for (uint32_t i = 0; i < capped; ++i) {
        const uint32_t off = rects_ptr + i * 16u;
        const uint32_t x1 = LoadGuestU32(base, off + 0);
        const uint32_t y1 = LoadGuestU32(base, off + 4);
        const uint32_t x2 = LoadGuestU32(base, off + 8);
        const uint32_t y2 = LoadGuestU32(base, off + 12);
        char rb[48];
        std::snprintf(rb, sizeof(rb), "%s(%u,%u)-(%u,%u)", i ? ", " : "", x1, y1, x2, y2);
        desc += rb;
      }
      if (count > capped) {
        desc += ", ...";
      }
      desc += "]";
    }

    std::lock_guard lock(st.data_mutex);
    st.begintiling_flags.Add(flags);
    st.begintiling_rects.Add(desc);
  }
  __imp__sub_82343B60(ctx, base);
}

// EndTiling (0x82343ED8):
//   r3=pDevice, r4=ResolveFlags, r5=pResolveRects, r6=pDestTexture,
//   r7=pClearColor, f1=ClearZ, r9=ClearStencil, r10=pParameters
REX_EXTERN(__imp__sub_82343ED8);
REX_HOOK_RAW(sub_82343ED8) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_82343ED8].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t flags = ctx.r4.u32;
    const uint32_t dest_tex = ctx.r6.u32;
    const int exp_bias = SignExtend6((flags >> 26) & 0x3Fu);
    std::string tex_desc = DescribeDestTexture(base, dest_tex);

    std::lock_guard lock(st.data_mutex);
    st.endtiling_flags.Add(flags);
    st.endtiling_exp_bias.Add(exp_bias);
    st.endtiling_dest_tex.Add(tex_desc);
  }
  __imp__sub_82343ED8(ctx, base);
}

// CreateQuery (0x82323F70): r3=pDevice, r4=D3DQUERYTYPE (8=EVENT, 9=OCCLUSION, 10=TIMESTAMP)
REX_EXTERN(__imp__sub_82323F70);
REX_HOOK_RAW(sub_82323F70) {
  if (TraceEnabled()) [[unlikely]] {
    auto& st = State();
    st.apis[kApi_82323F70].cur_frame.fetch_add(1, std::memory_order_relaxed);
    const uint32_t qtype = ctx.r4.u32;
    if (qtype < st.query_type_fast.size()) {
      st.query_type_fast[qtype].fetch_add(1, std::memory_order_relaxed);
    } else {
      std::lock_guard lock(st.data_mutex);
      st.query_type_overflow.Add(qtype);
    }
  }
  __imp__sub_82323F70(ctx, base);
}
