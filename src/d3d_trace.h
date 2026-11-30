// ssx - runtime D3D9 call trace for verifying static analysis and guiding HLE renderer design.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <rex/cvar.h>

struct PPCContext;

REXCVAR_DECLARE(bool, ssx_d3d_trace);

// Simple-counter D3D9 APIs whose REX_HOOK_RAW definitions live in
// src/native_renderer/d3d_hooks.cpp (shared between trace and native renderer).
#define SSX_D3D_SHARED_SIMPLE_APIS(X)                                  \
  X(8233D768, "Lifecycle", "SyncToPresentationInterval")               \
  X(8232C158, "Sync/Fences", "BlockUntilIdle")                         \
  X(8232C1D8, "Sync/Fences", "InsertFence")                            \
  X(8232C210, "Sync/Fences", "GetCurrentFence")                        \
  X(8232C258, "Sync/Fences", "BlockOnFence")                           \
  X(8232C2C0, "Sync/Fences", "IsFencePending")                         \
  X(8232C350, "Sync/Fences", "Resource_BlockUntilNotBusy")             \
  X(8232C3B8, "Sync/Fences", "Resource_IsBusy")                        \
  X(82336430, "Sync/Fences", "FlushHiZStencil")                        \
  X(823365E0, "Sync/Fences", "BlockOnAsyncResources")                  \
  X(82336940, "Sync/Fences", "SignalAsyncResources")                   \
  X(823347A0, "RT/DS/Clear/Resolve", "Clear")                          \
  X(82334860, "RT/DS/Clear/Resolve", "ClearF")                         \
  X(8232DE30, "Shaders/Input", "CreateVertexDeclaration")              \
  X(8232DEB0, "Shaders/Input", "SetShaderGPRAllocation")               \
  X(823294C8, "Textures/Resources", "D3DResource_Release")             \
  X(8232D170, "Constants", "SetVertexShaderConstantF")                 \
  X(8232D248, "Constants", "SetPixelShaderConstantF")                  \
  X(8234C9F8, "Constants", "GpuBeginShaderConstantF")                  \
  X(8234CA88, "Constants", "GpuLoadShaderConstantF")                   \
  X(823503B0, "StateBlocks", "StateBlock_Create")                      \
  X(82350428, "StateBlocks", "StateBlock_AddRef")                      \
  X(82350450, "StateBlocks", "StateBlock_Release")                     \
  X(823504C0, "StateBlocks", "StateBlock_Capture")                     \
  X(82350508, "StateBlocks", "StateBlock_Apply")                       \
  X(823439F0, "Tiling/ZPass", "SetPredication")                        \
  X(823443B0, "Tiling/ZPass", "BeginZPass")                            \
  X(82344648, "Tiling/ZPass", "EndZPass")                              \
  X(82324058, "Queries", "Query_Release")                              \
  X(823242B8, "Queries", "Query_Issue")                                \
  X(82324568, "Queries", "Query_GetData")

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

namespace ssx {

enum class SharedSimpleApi : size_t {
#define X_ENUM(ADDR, CAT, NAME) kApi_##ADDR,
  SSX_D3D_SHARED_SIMPLE_APIS(X_ENUM)
#undef X_ENUM
  kCount
};

enum class NeverRunApi : size_t {
#define X_ENUM(ADDR, CAT, NAME) kNever_##ADDR,
  SSX_D3D_NEVER_RUN_APIS(X_ENUM)
#undef X_ENUM
  kCount
};

extern std::atomic<bool> g_d3d_trace_enabled;

inline bool D3dTraceEnabled() noexcept {
  return g_d3d_trace_enabled.load(std::memory_order_relaxed);
}

// Called once during app setup (after cvars are initialized, before guest code runs)
// to prime the cached enabled flag.
void D3dTraceInit();

// Called from the existing sub_8233D770 (Swap) hook in src/overrides.cpp to mark
// frame boundaries and trigger periodic 10 s dumps to ssx_d3d_trace.txt.
void D3dTraceOnPresent();

// Called during app shutdown to flush the final ssx_d3d_trace.txt report.
void D3dTraceShutdown();

// Shared hook trace recorders called from src/native_renderer/d3d_hooks.cpp.
void D3dTraceSharedSimple(SharedSimpleApi api) noexcept;
void D3dTraceNeverRun(NeverRunApi api, uint32_t caller_lr);
void D3dTraceCreateDevice();
void D3dTraceResolve(PPCContext& ctx, uint8_t* base);
void D3dTraceDrawVertices(uint32_t prim_type);
void D3dTraceDrawIndexedVertices(uint32_t prim_type);
void D3dTraceDrawVerticesUP(uint32_t prim_type);
void D3dTraceDrawIndexedVerticesUP(uint32_t prim_type);
void D3dTraceBeginTiling(PPCContext& ctx, uint8_t* base);
void D3dTraceEndTiling(PPCContext& ctx, uint8_t* base);
void D3dTraceCreateQuery(uint32_t query_type);
void D3dTraceCreateVertexShader(uint8_t* base, uint32_t func_addr, uint32_t caller_lr);
void D3dTraceCreatePixelShader(uint8_t* base, uint32_t func_addr, uint32_t caller_lr);

}  // namespace ssx
