// ssx - Guest D3D9 hooks for the native Vulkan HLE renderer.
//
// Consolidates REX_HOOK_RAW definitions for all M0-active D3D9 entry points so
// every address has a single hook definition that:
//   1. Feeds --ssx_d3d_trace (when enabled) in both xenos and native modes.
//   2. Calls the original lifted guest function in xenos mode (or while
//      Direct3D_CreateDevice is initializing the guest D3DDevice struct).
//   3. Replaces ring-buffer / PM4 / CP-fence work with NativeRenderer in native mode.

#include "native_renderer/d3d_hooks.h"

#include <atomic>
#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "d3d_trace.h"
#include "native_renderer/native_graphics_system.h"
#include "native_renderer/native_renderer.h"
#include "native_renderer/state_decoder.h"
#include "native_renderer/texture_manager.h"
#include "native_renderer/shader_manager.h"

REXCVAR_DECLARE(bool, ssx_scene_full_res);

REXCVAR_DEFINE_STRING(ssx_renderer, "xenos", "SSX",
                      "Renderer backend: 'xenos' (default GPU emulation plugin) or 'native' "
                      "(Vulkan D3D9 HLE renderer).")
    .allowed({"xenos", "native"})
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(ssx_native_shader_test, false, "SSX",
                    "Smoke-test SpirvShaderTranslator on guest VS/PS microcode in "
                    "--ssx_renderer=native mode.");

REXCVAR_DEFINE_BOOL(ssx_native_vs_patch_test, false, "SSX",
                    "Verify byte-for-byte parity of host VS vfetch/interpolator patching "
                    "against guest d3d9 in --ssx_renderer=xenos mode.");

// Swap scheduler (sub_8233C870, hooked in src/overrides.cpp for --ssx_present_interval).
extern "C" REX_FUNC(sub_8233C870);

namespace {

std::atomic<bool> g_native_enabled{false};
std::atomic<bool> g_native_shader_test{false};
std::atomic<bool> g_native_texture_dump{false};
std::atomic<bool> g_vs_patch_test{false};
// True on the thread currently inside Direct3D_CreateDevice(HAL) so internal
// startup calls build the authentic guest D3DDevice struct.
thread_local bool g_in_create_device = false;
// Tracks whether sub_8233F5D0 or sub_8233F3C0 ran inside the current sub_8233F710 call.
thread_local uint32_t g_f710_patch_ran_depth = 0;
thread_local bool g_f710_patch_ran = false;

inline bool UseNativePath() noexcept {
  return g_native_enabled.load(std::memory_order_relaxed) && !g_in_create_device;
}

inline bool IsPlausibleGuestAddr(uint32_t addr) noexcept { return addr >= 0x10000u; }

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

inline void StoreGuestU32(uint8_t* base, uint32_t addr, uint32_t value) noexcept {
  rex::memory::store_and_swap<uint32_t>(rex::memory::GuestPtr(base, addr), value);
}

inline void StoreGuestU64(uint8_t* base, uint32_t addr, uint64_t value) noexcept {
  rex::memory::store_and_swap<uint64_t>(rex::memory::GuestPtr(base, addr), value);
}

inline uint8_t LoadGuestU8(uint8_t* base, uint32_t addr) noexcept {
  return *rex::memory::GuestPtr<const uint8_t*>(base, addr);
}

inline void StoreGuestU8(uint8_t* base, uint32_t addr, uint8_t value) noexcept {
  *rex::memory::GuestPtr<uint8_t*>(base, addr) = value;
}

inline void ClearDirtyStateBitmasks(uint8_t* base, uint32_t dev) noexcept {
  if (base && IsPlausibleGuestAddr(dev)) {
    std::memset(rex::memory::GuestPtr(base, dev), 0, 40);
  }
}

// Implements sub_8233CA20(dev, 0) / sub_8233D768(dev) without writing PM4
// packets to the ring buffer:
//   1. Marks *(cb_box + 4) = 1 (sync pending).
//   2. Computes presentation-interval flags and invokes sub_8233C870 (preserving
//      src/overrides.cpp's --ssx_present_interval hook).
//   3. Waits on NativeGraphicsSystem's VBlank condvar until sub_8233C740 clears
//      *(cb_box + 4) to 0 on the scheduled VBlank.
//   4. Sets bit 0x10 in *(uint8_t*)(dev + 11069) so Swap knows this frame synced.
void RunNativeSyncToPresentationInterval(PPCContext& parent_ctx, uint8_t* base, uint32_t dev) {
  if (!base || !IsPlausibleGuestAddr(dev)) {
    return;
  }

  // sub_8233CA20 starts by clearing predication state.
  StoreGuestU32(base, dev + 13092u, 0u);

  const uint32_t cb_box = LoadGuestU32(base, dev + 11028u);
  if (IsPlausibleGuestAddr(cb_box)) {
    StoreGuestU32(base, cb_box + 4u, 1u);
  }

  const uint32_t pres = LoadGuestU32(base, dev + 14000u);
  uint32_t interval_code = 0u;
  if (pres == 0u || pres == 1u) {
    interval_code = 1u;
  } else if (pres == 2u) {
    interval_code = 2u;
  } else if (pres == 4u) {
    interval_code = 3u;
  }
  const uint32_t lateness = (LoadGuestU32(base, dev + 12284u) >> 23) & 0x7Fu;
  const uint32_t flags = (interval_code << 8) | lateness;

  {
    rex::CallFrame frame(parent_ctx);
    frame.ctx.r3.u64 = flags;
    sub_8233C870(frame.ctx, base);
  }

  if (IsPlausibleGuestAddr(cb_box)) {
    if (auto* gs = ssx::native::NativeGraphicsSystem::Instance()) {
      gs->WaitForVblankSync(base, cb_box + 4u);
    } else {
      StoreGuestU32(base, cb_box + 4u, 0u);
    }
  }

  StoreGuestU8(base, dev + 11069u, uint8_t(LoadGuestU8(base, dev + 11069u) | 0x10u));
}

}  // namespace

namespace ssx::native {

void InitHooksMode() noexcept {
  const bool native = (REXCVAR_GET(ssx_renderer) == "native");
  const bool patch_test_req = REXCVAR_GET(ssx_native_vs_patch_test);
  if (native && patch_test_req) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true, std::memory_order_relaxed)) {
      REXLOG_WARN(
          "--ssx_native_vs_patch_test requires --ssx_renderer=xenos (guest Draw* is suppressed "
          "in native mode); parity test disabled.");
    }
  }
  g_native_enabled.store(native, std::memory_order_release);
  g_native_shader_test.store(native && REXCVAR_GET(ssx_native_shader_test),
                             std::memory_order_release);
  g_native_texture_dump.store(native && !REXCVAR_GET(ssx_native_texture_dump).empty(),
                              std::memory_order_release);
  g_vs_patch_test.store(!native && patch_test_req, std::memory_order_release);
}

bool IsEnabled() noexcept { return g_native_enabled.load(std::memory_order_relaxed); }

bool IsVsPatchTestEnabled() noexcept { return g_vs_patch_test.load(std::memory_order_relaxed); }

void OnSwap(PPCContext& ctx, uint8_t* base) {
  const uint32_t dev = ctx.r3.u32;
  const uint32_t frontbuffer = ctx.r4.u32;

  if (base && IsPlausibleGuestAddr(dev)) {
    // Increment queued swap counter at dev + 16968 (matches sub_8233D770).
    StoreGuestU32(base, dev + 16968u, LoadGuestU32(base, dev + 16968u) + 1u);

    // Copy 52-byte D3DTexture header into dev + 15248 (matches sub_8233D770).
    if (IsPlausibleGuestAddr(frontbuffer)) {
      std::memcpy(rex::memory::GuestPtr(base, dev + 15248u),
                  rex::memory::GuestPtr<const void*>(base, frontbuffer), 52);
    }

    // If SyncToPresentationInterval was not already run this frame, run it now.
    const uint8_t sync_bits = LoadGuestU8(base, dev + 11069u);
    if ((sync_bits & 0x10u) == 0u) {
      RunNativeSyncToPresentationInterval(ctx, base, dev);
    }
    StoreGuestU8(base, dev + 11069u, uint8_t(LoadGuestU8(base, dev + 11069u) & ~0x10u));

    const uint32_t swap_cb = LoadGuestU32(base, dev + 13916u);
    if (swap_cb != 0u) {
      static std::atomic<bool> warned_swap_cb{false};
      if (!warned_swap_cb.exchange(true, std::memory_order_relaxed)) {
        REXLOG_WARN("NativeRenderer: non-null swap callback 0x{:08X} at dev+13916", swap_cb);
      }
    }
  }

  NativeRenderer::Get().Swap(base, dev, frontbuffer);
  ctx.r3.u64 = 0;
}

}  // namespace ssx::native

// ============================================================================
// Lifecycle & Frame Pacing
// ============================================================================

// Direct3D_CreateDevice (0x823361E0):
//   r3=Adapter, r4=DeviceType (2 = command-buffer dummy, !=2 = HAL),
//   r5=Unused, r6=BehaviorFlags, r7=pPresentationParameters,
//   r8=ppReturnedDeviceInterface (*r8 receives D3DDevice* — verified in ssx_recomp.104.cpp).
REX_EXTERN(__imp__sub_823361E0);
REX_HOOK_RAW(sub_823361E0) {
  ssx::native::InitHooksMode();
  ssx::D3dTraceCreateDevice();

  const uint32_t device_type = ctx.r4.u32;
  const uint32_t out_device_ptr_addr = ctx.r8.u32;
  const bool is_hal_create = ssx::native::IsEnabled() && (device_type != 2u);

  if (is_hal_create) {
    g_in_create_device = true;
  }
  __imp__sub_823361E0(ctx, base);
  if (is_hal_create) {
    g_in_create_device = false;
    if (ctx.r3.u32 == 0u && IsPlausibleGuestAddr(out_device_ptr_addr)) {
      const uint32_t p_device = LoadGuestU32(base, out_device_ptr_addr);
      ssx::native::NativeRenderer::Get().OnCreateDevice(base, p_device);
      if (auto* gs = ssx::native::NativeGraphicsSystem::Instance()) {
        gs->MarkDeviceCreated();
      }
    }
  }
}

// SyncToPresentationInterval (0x8233D768)
REX_EXTERN(__imp__sub_8233D768);
REX_HOOK_RAW(sub_8233D768) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8233D768);
  }
  if (!UseNativePath()) {
    __imp__sub_8233D768(ctx, base);
    return;
  }
  RunNativeSyncToPresentationInterval(ctx, base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// ============================================================================
// Host Fence Timeline & Synchronization
// ============================================================================

// BlockUntilIdle (0x8232C158)
REX_EXTERN(__imp__sub_8232C158);
REX_HOOK_RAW(sub_8232C158) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C158);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C158(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().BlockUntilIdle(base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// InsertFence (0x8232C1D8)
REX_EXTERN(__imp__sub_8232C1D8);
REX_HOOK_RAW(sub_8232C1D8) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C1D8);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C1D8(ctx, base);
    return;
  }
  ctx.r3.u64 = ssx::native::NativeRenderer::Get().InsertFence(base, ctx.r3.u32);
}

// GetCurrentFence (0x8232C210): no pDevice parameter in guest ABI
REX_EXTERN(__imp__sub_8232C210);
REX_HOOK_RAW(sub_8232C210) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C210);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C210(ctx, base);
    return;
  }
  ctx.r3.u64 = ssx::native::NativeRenderer::Get().GetCurrentFence(base);
}

// BlockOnFence (0x8232C258): r3=fence (no pDevice parameter)
REX_EXTERN(__imp__sub_8232C258);
REX_HOOK_RAW(sub_8232C258) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C258);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C258(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().BlockOnFence(base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// IsFencePending (0x8232C2C0): r3=fence (no pDevice parameter)
REX_EXTERN(__imp__sub_8232C2C0);
REX_HOOK_RAW(sub_8232C2C0) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C2C0);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C2C0(ctx, base);
    return;
  }
  ctx.r3.u64 = ssx::native::NativeRenderer::Get().IsFencePending(base, ctx.r3.u32);
}

// Resource_BlockUntilNotBusy (0x8232C350): r3=pResource
REX_EXTERN(__imp__sub_8232C350);
REX_HOOK_RAW(sub_8232C350) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C350);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C350(ctx, base);
    return;
  }
  const uint32_t res = ctx.r3.u32;
  if (IsPlausibleGuestAddr(res)) {
    const uint32_t fence = LoadGuestU32(base, res + 8u);
    ssx::native::NativeRenderer::Get().BlockOnFence(base, fence);
  }
  ctx.r3.u64 = 0;
}

// Resource_IsBusy (0x8232C3B8): r3=pResource
REX_EXTERN(__imp__sub_8232C3B8);
REX_HOOK_RAW(sub_8232C3B8) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232C3B8);
  }
  if (!UseNativePath()) {
    __imp__sub_8232C3B8(ctx, base);
    return;
  }
  const uint32_t res = ctx.r3.u32;
  uint32_t busy = 0u;
  if (IsPlausibleGuestAddr(res)) {
    const uint32_t fence = LoadGuestU32(base, res + 8u);
    busy = ssx::native::NativeRenderer::Get().IsFencePending(base, fence);
  }
  ctx.r3.u64 = busy;
}

// Internal D3D fence-wait helper (0x8232BD48): r3=pDevice, r4=fence.
// Catching this internal helper guarantees no internal D3D path (e.g. Resource_Lock)
// ever enters sub_82335DE0 ("ERR[D3D]: The GPU is hung!").
REX_EXTERN(__imp__sub_8232BD48);
REX_HOOK_RAW(sub_8232BD48) {
  if (!UseNativePath()) {
    __imp__sub_8232BD48(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().BlockOnFence(base, ctx.r4.u32);
  ctx.r3.u64 = 0;
}

// BlockOnAsyncResources (0x823365E0): r8=Flags
REX_EXTERN(__imp__sub_823365E0);
REX_HOOK_RAW(sub_823365E0) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_823365E0);
  }
  if (!UseNativePath()) {
    __imp__sub_823365E0(ctx, base);
    return;
  }
  ctx.r3.u64 = ssx::native::NativeRenderer::Get().BlockOnAsyncResources(ctx.r8.u32);
}

// SignalAsyncResources (0x82336940): r3=pDevice, r4=token (64-bit)
REX_EXTERN(__imp__sub_82336940);
REX_HOOK_RAW(sub_82336940) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_82336940);
  }
  if (!UseNativePath()) {
    __imp__sub_82336940(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().SignalAsyncResources(ctx.r4.u64);
  ctx.r3.u64 = 0;
}

// ============================================================================
// Resource Lock & GPU Cache Invalidation Ring-Write Avoidance
// ============================================================================

// Internal D3DResource lock helper (0x82328E80):
//   Caller passes Flags at stack[r1 + 84]. Bit 0x2 is D3D's internal skip-surface-sync
//   flag (already used by IB_Lock in sub_823298A8). Setting bit 0x2 in native mode
//   preserves authentic pointer/dirty-range bookkeeping for VB_Lock, IB_Lock, and
//   Texture_LockRect while suppressing PM4_SURFACE_SYNC ring writes.
REX_EXTERN(__imp__sub_82328E80);
REX_HOOK_RAW(sub_82328E80) {
  if (UseNativePath() && IsPlausibleGuestAddr(ctx.r1.u32 + 84u)) {
    const uint32_t flags = LoadGuestU32(base, ctx.r1.u32 + 84u);
    StoreGuestU32(base, ctx.r1.u32 + 84u, flags | 0x2u);
    // Locked VB/IB/texture data may change: refresh de-duplicated ring copies.
    ssx::native::NativeRenderer::Get().NotifyGuestBufferWrite();
  }
  __imp__sub_82328E80(ctx, base);
}

// Internal GpuInvalidateGpuCache (0x8232A220): suppresses Xenos L1 cache-invalidation PM4.
REX_EXTERN(__imp__sub_8232A220);
REX_HOOK_RAW(sub_8232A220) {
  if (!UseNativePath()) {
    __imp__sub_8232A220(ctx, base);
    return;
  }
}

// ============================================================================
// Ring-Writing State Helpers & Constants
// ============================================================================

// FlushHiZStencil (0x82336430)
REX_EXTERN(__imp__sub_82336430);
REX_HOOK_RAW(sub_82336430) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_82336430);
  }
  if (!UseNativePath()) {
    __imp__sub_82336430(ctx, base);
    return;
  }
  ctx.r3.u64 = 0;
}

// SetShaderGPRAllocation (0x8232DEB0)
REX_EXTERN(__imp__sub_8232DEB0);
REX_HOOK_RAW(sub_8232DEB0) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232DEB0);
  }
  if (!UseNativePath()) {
    __imp__sub_8232DEB0(ctx, base);
    return;
  }
  ctx.r3.u64 = 0;
}

// SetPredication (0x823439F0) - Risk R8 verification
REX_EXTERN(__imp__sub_823439F0);
REX_HOOK_RAW(sub_823439F0) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_823439F0);
  }
  if (!UseNativePath()) {
    __imp__sub_823439F0(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().OnSetPredication(base, ctx.r3.u32, ctx.r4.u32,
                                                      static_cast<uint32_t>(ctx.lr));
  ctx.r3.u64 = 0;
}

// Internal scissor ring flush (0x82320200, called by SetRenderTarget / SetScissorRect / SetViewport)
REX_EXTERN(__imp__sub_82320200);
REX_HOOK_RAW(sub_82320200) {
  if (!UseNativePath()) {
    __imp__sub_82320200(ctx, base);
    return;
  }
}

// SetVertexShaderConstantF (0x8232D170): r3=pDevice, r4=StartReg, r5=pConstantData, r6=Bytes(vec4*16? check!)
// Note: Xbox 360 D3DDevice_SetVertexShaderConstantFinternal sub_8232D170 takes r4=StartRegister,
// r5=pConstantData, r6=Vector4fCount (or bytes; original also writes dev+1920 shadow bank with zero PM4).
REX_EXTERN(__imp__sub_8232D170);
REX_HOOK_RAW(sub_8232D170) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232D170);
  }
  if (!UseNativePath()) {
    __imp__sub_8232D170(ctx, base);
    return;
  }
  // Keep guest shadow bank at dev+1920 coherent via original (pure memory copy, no ring writes)
  // and mirror into NativeRenderer's host float bank.
  const uint32_t dev_addr = ctx.r3.u32;
  const uint32_t start_reg = ctx.r4.u32;
  const uint32_t data_ptr = ctx.r5.u32;
  const uint32_t count = ctx.r6.u32;
  auto& renderer = ssx::native::NativeRenderer::Get();
  renderer.SyncDirtyFloatConstants(base, dev_addr);
  __imp__sub_8232D170(ctx, base);
  renderer.SetVertexShaderConstantF(base, start_reg, data_ptr, count);
  if (IsPlausibleGuestAddr(dev_addr)) {
    StoreGuestU64(base, dev_addr + 0u, 0ull);
  }
}

// SetPixelShaderConstantF (0x8232D248)
REX_EXTERN(__imp__sub_8232D248);
REX_HOOK_RAW(sub_8232D248) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232D248);
  }
  if (!UseNativePath()) {
    __imp__sub_8232D248(ctx, base);
    return;
  }
  const uint32_t dev_addr = ctx.r3.u32;
  const uint32_t start_reg = ctx.r4.u32;
  const uint32_t data_ptr = ctx.r5.u32;
  const uint32_t count = ctx.r6.u32;
  auto& renderer = ssx::native::NativeRenderer::Get();
  renderer.SyncDirtyFloatConstants(base, dev_addr);
  __imp__sub_8232D248(ctx, base);
  renderer.SetPixelShaderConstantF(base, start_reg, data_ptr, count);
  if (IsPlausibleGuestAddr(dev_addr)) {
    StoreGuestU64(base, dev_addr + 8u, 0ull);
  }
}

// GpuLoadShaderConstantF (0x8234CA88): r3=pDevice, r4=Stage(0 VS, 1 PS),
// r5=StartReg, r6=pData, r7=Vec4Count (combined index = (r4 << 8) + r5).
REX_EXTERN(__imp__sub_8234CA88);
REX_HOOK_RAW(sub_8234CA88) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8234CA88);
  }
  if (!UseNativePath()) {
    __imp__sub_8234CA88(ctx, base);
    return;
  }
  const uint32_t combined = (ctx.r4.u32 << 8) + ctx.r5.u32;
  const uint32_t data_ptr = ctx.r6.u32;
  const uint32_t vec4_count = ctx.r7.u32;
  auto& renderer = ssx::native::NativeRenderer::Get();
  renderer.SyncDirtyFloatConstants(base, ctx.r3.u32);
  if (combined < 256u) {
    renderer.SetVertexShaderConstantF(base, combined, data_ptr, vec4_count);
  } else if (combined < 512u) {
    renderer.SetPixelShaderConstantF(base, combined - 256u, data_ptr, vec4_count);
  }
  ctx.r3.u64 = 0;
}

// GpuBeginShaderConstantF (0x8234C9F8): 0 hits in trace; provide scratch pointer if ever called.
REX_EXTERN(__imp__sub_8234C9F8);
REX_HOOK_RAW(sub_8234C9F8) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8234C9F8);
  }
  if (!UseNativePath()) {
    __imp__sub_8234C9F8(ctx, base);
    return;
  }
  static std::atomic<uint32_t> scratch_guest_va{0};
  static std::atomic<bool> warned{false};
  if (!warned.exchange(true, std::memory_order_relaxed)) {
    REXLOG_WARN("NativeRenderer: GpuBeginShaderConstantF (0x8234C9F8) called from LR=0x{:08X}",
                static_cast<uint32_t>(ctx.lr));
  }
  uint32_t buf = scratch_guest_va.load(std::memory_order_acquire);
  if (buf == 0u) {
    if (auto* ks = rex::system::kernel_state()) {
      buf = ks->memory()->SystemHeapAlloc(4096u, 16u, rex::memory::kSystemHeapPhysical);
      scratch_guest_va.store(buf, std::memory_order_release);
    }
  }
  if (IsPlausibleGuestAddr(ctx.r5.u32)) {
    StoreGuestU32(base, ctx.r5.u32, buf);
  }
  ctx.r3.u64 = 0;
}

// ============================================================================
// Clears, Resolves, and Draws (recorded as Vulkan commands in native mode)
// ============================================================================

// Clear (0x823347A0)
REX_EXTERN(__imp__sub_823347A0);
REX_HOOK_RAW(sub_823347A0) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_823347A0);
  }
  // Native mode also runs the original: it converts the D3DCOLOR to a float4 and
  // calls ClearF (sub_82334860, hooked below) per rectangle without ring writes.
  __imp__sub_823347A0(ctx, base);
}

// ClearF (0x82334860)
REX_EXTERN(__imp__sub_82334860);
REX_HOOK_RAW(sub_82334860) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_82334860);
  }
  // With --ssx_scene_full_res the race post-FX chain clears a 1280x720
  // color+depth+stencil surface in one ClearF while the depth is at EDRAM base
  // 1440. Only 608 of its 720 tiles fit in EDRAM, so the depth/stencil part of
  // that clear wraps 112 tiles onto the base-0 color (visible on xenos as a
  // translucent band + ghosted HUD at the bottom). The full-size surface is only
  // depth/stencil-tested (depth writes are off), so keep the full color clear and
  // skip its depth/stencil clear; native keeps its 1280x720 host depth image and
  // RenderTargetManager tracks just the addressable 608 tiles.
  const uint32_t clear_dev = ctx.r3.u32;
  const uint32_t clear_flags = ctx.r4.u32;
  // Only the real D3D device clear carries the device pointer in r3; the same
  // lifted helper is also reached through internal calls with other pointers.
  uint32_t global_dev = 0;
  const uint32_t global_slot = LoadGuestU32(base, 0x820007FCu);
  if (IsPlausibleGuestAddr(global_slot)) {
    global_dev = LoadGuestU32(base, global_slot);
  }
  if (REXCVAR_GET(ssx_scene_full_res) && clear_dev != 0u && clear_dev == global_dev &&
      (clear_flags & 0x30u) != 0u && IsPlausibleGuestAddr(clear_dev) &&
      (LoadGuestU32(base, clear_dev + 10376u) & 0xFFFu) == 1440u) {
    const uint32_t ds_surface =
        LoadGuestU32(base, clear_dev + ssx::native::dev_offsets::kDepthStencil);
    uint32_t ds_width = 0, ds_height = 0;
    if (IsPlausibleGuestAddr(ds_surface)) {
      const uint32_t size_word = LoadGuestU32(base, ds_surface + 36u);
      ds_width = ((size_word >> 18u) & 0x3FFFu) + 1u;
      ds_height = ((size_word >> 3u) & 0x7FFFu) + 1u;
    }
    if (ds_width == 1280u && ds_height == 720u) {
      // Keep the full-surface color clear; drop the out-of-range depth/stencil
      // clear (the surface's depth is write-disabled for all its draws).
      ctx.r4.u64 = clear_flags & ~0x30u;
      if (UseNativePath()) {
        ssx::native::NativeRenderer::Get().ClearF(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                                                  ctx.r6.u32, float(ctx.f1.f64), ctx.r8.u32);
      } else {
        __imp__sub_82334860(ctx, base);
      }
      ctx.r3.u64 = 0;
      return;
    }
  }
  if (!UseNativePath()) {
    __imp__sub_82334860(ctx, base);
    return;
  }
  // ClearF: r3=dev, r4=Flags, r5=pRect, r6=pColor (float4), f1=Z, r8=Stencil.
  ssx::native::NativeRenderer::Get().ClearF(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                                            float(ctx.f1.f64), ctx.r8.u32);
  ctx.r3.u64 = 0;
}

// Resolve (0x823418A8)
REX_EXTERN(__imp__sub_823418A8);
REX_HOOK_RAW(sub_823418A8) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceResolve(ctx, base);
  }
  if (!UseNativePath()) {
    __imp__sub_823418A8(ctx, base);
    return;
  }
  // r3=dev, r4=Flags, r5=pSrcRect, r6=pDestTexture, r7=pDestPoint, r8=Level, r9=Slice,
  // r10=pClearColor, f1=ClearZ, *(r1 + 92)=ClearStencil.
  const uint32_t clear_stencil = LoadGuestU32(base, ctx.r1.u32 + 92u);
  ssx::native::NativeRenderer::Get().Resolve(
      base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32,
      ctx.r10.u32, float(ctx.f1.f64), clear_stencil);
  ctx.r3.u64 = 0;
}

// DrawVertices (0x82335488)
REX_EXTERN(__imp__sub_82335488);
REX_HOOK_RAW(sub_82335488) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceDrawVertices(ctx.r4.u32);
  }
  if (!UseNativePath()) {
    __imp__sub_82335488(ctx, base);
    return;
  }
  if (g_native_texture_dump.load(std::memory_order_relaxed)) [[unlikely]] {
    ssx::native::NativeRenderer::Get().OnDrawForTextureDump(base, ctx.r3.u32);
  }
  // r4=PrimType, r5=StartVertex, r6=VertexCount.
  ssx::native::NativeRenderer::Get().DrawAuto(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,
                                              ctx.r6.u32);
  ClearDirtyStateBitmasks(base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// DrawIndexedVertices (0x823358A0)
REX_EXTERN(__imp__sub_823358A0);
REX_HOOK_RAW(sub_823358A0) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceDrawIndexedVertices(ctx.r4.u32);
  }
  if (!UseNativePath()) {
    __imp__sub_823358A0(ctx, base);
    return;
  }
  if (g_native_texture_dump.load(std::memory_order_relaxed)) [[unlikely]] {
    ssx::native::NativeRenderer::Get().OnDrawForTextureDump(base, ctx.r3.u32);
  }
  // r4=PrimType, r5=BaseVertexIndex, r6=StartIndex, r7=IndexCount.
  ssx::native::NativeRenderer::Get().DrawIndexed(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.s32,
                                                 ctx.r6.u32, ctx.r7.u32);
  ClearDirtyStateBitmasks(base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// DrawVerticesUP (0x82334E60)
REX_EXTERN(__imp__sub_82334E60);
REX_HOOK_RAW(sub_82334E60) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceDrawVerticesUP(ctx.r4.u32);
  }
  if (!UseNativePath()) {
    __imp__sub_82334E60(ctx, base);
    return;
  }
  if (g_native_texture_dump.load(std::memory_order_relaxed)) [[unlikely]] {
    ssx::native::NativeRenderer::Get().OnDrawForTextureDump(base, ctx.r3.u32);
  }
  // r4=PrimType, r5=VertexCount, r6=pVertexData, r7=Stride (verified from sub_82334E60:
  // memcpy(sub_823349A0(dev, prim, count, stride), data, count * stride)).
  ssx::native::NativeRenderer::Get().DrawUP(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                                            ctx.r7.u32);
  ClearDirtyStateBitmasks(base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// DrawIndexedVerticesUP (0x823353E8): 0 hits in trace; warn once if ever called.
REX_EXTERN(__imp__sub_823353E8);
REX_HOOK_RAW(sub_823353E8) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceDrawIndexedVerticesUP(ctx.r4.u32);
  }
  if (!UseNativePath()) {
    __imp__sub_823353E8(ctx, base);
    return;
  }
  static std::atomic<bool> warned{false};
  if (!warned.exchange(true, std::memory_order_relaxed)) {
    REXLOG_WARN("NativeRenderer: DrawIndexedVerticesUP (0x823353E8) called from LR=0x{:08X}",
                static_cast<uint32_t>(ctx.lr));
  }
  ssx::native::NativeRenderer::Get().SyncDirtyFloatConstants(base, ctx.r3.u32);
  ClearDirtyStateBitmasks(base, ctx.r3.u32);
  ctx.r3.u64 = 0;
}

// ============================================================================
// Dead-Path Traps (Confirmed 0 runtime hits in SSX)
// ============================================================================

#define DEFINE_SHARED_SIMPLE_DEAD_TRAP(ADDR, NAME)                              \
  REX_EXTERN(__imp__sub_##ADDR);                                                \
  REX_HOOK_RAW(sub_##ADDR) {                                                    \
    if (ssx::D3dTraceEnabled()) [[unlikely]] {                                  \
      ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_##ADDR);             \
    }                                                                           \
    if (!UseNativePath()) {                                                     \
      __imp__sub_##ADDR(ctx, base);                                             \
      return;                                                                   \
    }                                                                           \
    ssx::native::NativeRenderer::Get().RecordDeadPathTrap(                      \
        NAME, 0x##ADDR##u, static_cast<uint32_t>(ctx.lr));                      \
    ctx.r3.u64 = 0;                                                             \
  }

DEFINE_SHARED_SIMPLE_DEAD_TRAP(823503B0, "StateBlock_Create")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(82350428, "StateBlock_AddRef")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(82350450, "StateBlock_Release")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(823504C0, "StateBlock_Capture")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(82350508, "StateBlock_Apply")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(823443B0, "BeginZPass")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(82344648, "EndZPass")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(82324058, "Query_Release")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(823242B8, "Query_Issue")
DEFINE_SHARED_SIMPLE_DEAD_TRAP(82324568, "Query_GetData")
#undef DEFINE_SHARED_SIMPLE_DEAD_TRAP

// BeginTiling (0x82343B60)
REX_EXTERN(__imp__sub_82343B60);
REX_HOOK_RAW(sub_82343B60) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceBeginTiling(ctx, base);
  }
  if (!UseNativePath()) {
    __imp__sub_82343B60(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().RecordDeadPathTrap(
      "BeginTiling", 0x82343B60u, static_cast<uint32_t>(ctx.lr));
  ctx.r3.u64 = 0;
}

// EndTiling (0x82343ED8)
REX_EXTERN(__imp__sub_82343ED8);
REX_HOOK_RAW(sub_82343ED8) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceEndTiling(ctx, base);
  }
  if (!UseNativePath()) {
    __imp__sub_82343ED8(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().RecordDeadPathTrap(
      "EndTiling", 0x82343ED8u, static_cast<uint32_t>(ctx.lr));
  ctx.r3.u64 = 0;
}

// CreateQuery (0x82323F70)
REX_EXTERN(__imp__sub_82323F70);
REX_HOOK_RAW(sub_82323F70) {
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceCreateQuery(ctx.r4.u32);
  }
  if (!UseNativePath()) {
    __imp__sub_82323F70(ctx, base);
    return;
  }
  ssx::native::NativeRenderer::Get().RecordDeadPathTrap(
      "CreateQuery", 0x82323F70u, static_cast<uint32_t>(ctx.lr));
  ctx.r3.u64 = 0;
}

// All 36 "should never run" paths (CmdBuf_D3D, CmdBuf_EA, DirectPM4_EA, MemExport_EA, DeadShader_EA)
#define DEFINE_NEVER_RUN_CONSOLIDATED_HOOK(ADDR, CAT, NAME)                     \
  REX_EXTERN(__imp__sub_##ADDR);                                                \
  REX_HOOK_RAW(sub_##ADDR) {                                                    \
    if (ssx::D3dTraceEnabled()) [[unlikely]] {                                  \
      ssx::D3dTraceNeverRun(ssx::NeverRunApi::kNever_##ADDR,                    \
                            static_cast<uint32_t>(ctx.lr));                     \
    }                                                                           \
    if (!UseNativePath()) {                                                     \
      __imp__sub_##ADDR(ctx, base);                                             \
      return;                                                                   \
    }                                                                           \
    ssx::native::NativeRenderer::Get().RecordDeadPathTrap(                      \
        NAME, 0x##ADDR##u, static_cast<uint32_t>(ctx.lr));                      \
    ctx.r3.u64 = 0;                                                             \
  }

SSX_D3D_NEVER_RUN_APIS(DEFINE_NEVER_RUN_CONSOLIDATED_HOOK)
#undef DEFINE_NEVER_RUN_CONSOLIDATED_HOOK

// ============================================================================
// Shaders, Vertex Declarations & VS Patch Parity Test
// ============================================================================

// CreateVertexShader (0x8232D9A8): r3=pFunction, returns D3DVertexShader* in r3.
REX_EXTERN(__imp__sub_8232D9A8);
REX_HOOK_RAW(sub_8232D9A8) {
  const uint32_t func_addr = ctx.r3.u32;
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceCreateVertexShader(base, func_addr, static_cast<uint32_t>(ctx.lr));
  }
  if (g_native_shader_test.load(std::memory_order_relaxed)) [[unlikely]] {
    ssx::native::NativeRenderer::Get().OnCreateShaderForTest(/*is_pixel=*/false, base, func_addr);
  }
  __imp__sub_8232D9A8(ctx, base);
  if (ctx.r3.u32 != 0u &&
      (ssx::native::IsEnabled() || g_vs_patch_test.load(std::memory_order_relaxed))) {
    ssx::native::ShaderManager::Get().OnCreateVertexShader(base, func_addr, ctx.r3.u32);
  }
}

// CreatePixelShader (0x8232D5C8): r3=pFunction, returns D3DPixelShader* in r3.
REX_EXTERN(__imp__sub_8232D5C8);
REX_HOOK_RAW(sub_8232D5C8) {
  const uint32_t func_addr = ctx.r3.u32;
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceCreatePixelShader(base, func_addr, static_cast<uint32_t>(ctx.lr));
  }
  if (g_native_shader_test.load(std::memory_order_relaxed)) [[unlikely]] {
    ssx::native::NativeRenderer::Get().OnCreateShaderForTest(/*is_pixel=*/true, base, func_addr);
  }
  __imp__sub_8232D5C8(ctx, base);
  if (ctx.r3.u32 != 0u &&
      (ssx::native::IsEnabled() || g_vs_patch_test.load(std::memory_order_relaxed))) {
    ssx::native::ShaderManager::Get().OnCreatePixelShader(base, func_addr, ctx.r3.u32);
  }
}

// CreateVertexDeclaration (0x8232DE30): r3=pElements, returns D3DVertexDeclaration* in r3.
REX_EXTERN(__imp__sub_8232DE30);
REX_HOOK_RAW(sub_8232DE30) {
  const uint32_t elems_addr = ctx.r3.u32;
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_8232DE30);
  }
  __imp__sub_8232DE30(ctx, base);
  if (ctx.r3.u32 != 0u &&
      (ssx::native::IsEnabled() || g_vs_patch_test.load(std::memory_order_relaxed))) {
    ssx::native::ShaderManager::Get().OnCreateVertexDeclaration(base, elems_addr, ctx.r3.u32);
  }
}

// D3DResource_Release (0x823294C8): r3=pResource, returns new refcount in r3 (0 if freed).
REX_EXTERN(__imp__sub_823294C8);
REX_HOOK_RAW(sub_823294C8) {
  const uint32_t res_addr = ctx.r3.u32;
  if (ssx::D3dTraceEnabled()) [[unlikely]] {
    ssx::D3dTraceSharedSimple(ssx::SharedSimpleApi::kApi_823294C8);
  }
  __imp__sub_823294C8(ctx, base);
  if (ctx.r3.u32 == 0u &&
      (ssx::native::IsEnabled() || g_vs_patch_test.load(std::memory_order_relaxed))) {
    ssx::native::ShaderManager::Get().OnResourceReleased(res_addr);
  }
}

// Draw-time VS/PS coordinator (0x8233F710): r3=dev, r4=dirty16.
REX_EXTERN(__imp__sub_8233F710);
REX_HOOK_RAW(sub_8233F710) {
  if (!g_vs_patch_test.load(std::memory_order_relaxed)) [[likely]] {
    __imp__sub_8233F710(ctx, base);
    return;
  }
  const uint32_t dev = ctx.r3.u32;
  ++g_f710_patch_ran_depth;
  if (g_f710_patch_ran_depth == 1u) {
    g_f710_patch_ran = false;
  }
  __imp__sub_8233F710(ctx, base);
  const bool ran_patcher = g_f710_patch_ran;
  --g_f710_patch_ran_depth;
  ssx::native::ShaderManager::Get().RecordF710Call(base, dev, ran_patcher);
}

// Fast in-place pPhys vfetch patch / cache check (0x8233F5D0):
//   r3=dev, r4=pVS, r5=pVDecl, r6=slot. Returns 1 in r3 on success/hit, 0 to fall back to F3C0.
REX_EXTERN(__imp__sub_8233F5D0);
REX_HOOK_RAW(sub_8233F5D0) {
  if (!g_vs_patch_test.load(std::memory_order_relaxed)) [[likely]] {
    __imp__sub_8233F5D0(ctx, base);
    return;
  }
  const uint32_t dev = ctx.r3.u32;
  const uint32_t vs_addr = ctx.r4.u32;
  const uint32_t vdecl_addr = ctx.r5.u32;
  const uint32_t slot = ctx.r6.u32;
  __imp__sub_8233F5D0(ctx, base);
  if (ctx.r3.u32 != 0u) {
    g_f710_patch_ran = true;
    ssx::native::ShaderManager::Get().VerifyGuestPatchedVsF5D0(base, dev, vs_addr, vdecl_addr,
                                                              slot);
  }
}

// Ring-buffer IM_LOAD_IMMEDIATE + F280/EAD0 fallback (0x8233F3C0):
//   r3=dev, r4=interp_mismatch, r5=pVS, r6=sq_prog_ptr, r7=pVDecl, r8=vs_sub, r9=ps_sub, r10=slot.
REX_EXTERN(__imp__sub_8233F3C0);
REX_HOOK_RAW(sub_8233F3C0) {
  if (!g_vs_patch_test.load(std::memory_order_relaxed)) [[likely]] {
    __imp__sub_8233F3C0(ctx, base);
    return;
  }
  const uint32_t dev = ctx.r3.u32;
  const bool interp_mismatch = (ctx.r4.u32 != 0u);
  const uint32_t vs_addr = ctx.r5.u32;
  const uint32_t sq_prog_ptr = ctx.r6.u32;
  const uint32_t vdecl_addr = ctx.r7.u32;
  const uint32_t vs_sub = ctx.r8.u32;
  const uint32_t ps_sub = ctx.r9.u32;
  const uint32_t slot = ctx.r10.u32;

  const uint32_t pre_wptr = IsPlausibleGuestAddr(dev) ? LoadGuestU32(base, dev + 48u) : 0u;
  const uint32_t pre_sq_prog =
      IsPlausibleGuestAddr(sq_prog_ptr) ? LoadGuestU32(base, sq_prog_ptr) : 0u;

  __imp__sub_8233F3C0(ctx, base);
  g_f710_patch_ran = true;

  if (!IsPlausibleGuestAddr(dev) || !IsPlausibleGuestAddr(vs_sub)) {
    return;
  }
  const uint32_t post_wptr = LoadGuestU32(base, dev + 48u);
  const uint32_t ucode_bytes = LoadGuestU32(base, vs_sub + 4u);
  const uint32_t ucode_dwords = ucode_bytes >> 2;
  if (post_wptr == pre_wptr || ucode_bytes == 0u || (ucode_bytes % 4u) != 0u ||
      post_wptr <= ucode_bytes + 8u) {
    return;
  }
  const uint32_t r24 = post_wptr - ucode_bytes;
  const uint32_t expected_hdr = 0xC0002B00u | (((ucode_dwords + 1u) & 0x3FFFu) << 16);
  if (LoadGuestU32(base, r24 - 8u) != expected_hdr ||
      LoadGuestU32(base, r24) != (ucode_dwords & 0x3FFFu)) {
    REXLOG_WARN("VS patch parity: unexpected IM_LOAD_IMMEDIATE ring layout at 0x{:08X} "
                "(hdr=0x{:08X} exp=0x{:08X}, dw=0x{:08X} exp=0x{:08X})",
                r24, LoadGuestU32(base, r24 - 8u), expected_hdr, LoadGuestU32(base, r24),
                ucode_dwords & 0x3FFFu);
    return;
  }
  const uint32_t r26 = r24 + 4u;
  const uint32_t post_sq_prog =
      IsPlausibleGuestAddr(sq_prog_ptr) ? LoadGuestU32(base, sq_prog_ptr) : 0u;
  ssx::native::ShaderManager::Get().VerifyGuestPatchedVsF3C0(
      base, dev, interp_mismatch, vs_addr, vdecl_addr, vs_sub, ps_sub, slot, r26, pre_sq_prog,
      post_sq_prog);
}
