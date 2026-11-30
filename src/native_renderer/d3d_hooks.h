// ssx - Guest D3D9 hooks for the native Vulkan HLE renderer (consolidated with d3d_trace).

#pragma once

#include <cstdint>

#include <rex/cvar.h>

struct PPCContext;

REXCVAR_DECLARE(std::string, ssx_renderer);
REXCVAR_DECLARE(bool, ssx_native_shader_test);
REXCVAR_DECLARE(bool, ssx_native_vs_patch_test);

namespace ssx::native {

// Caches whether --ssx_renderer=native is active (called during app setup).
void InitHooksMode() noexcept;

// Fast-path mode queries used by consolidated D3D9 hooks.
bool IsEnabled() noexcept;
bool IsVsPatchTestEnabled() noexcept;

// Native implementation of sub_8233D770 (Swap), called from src/overrides.cpp.
void OnSwap(PPCContext& ctx, uint8_t* base);

}  // namespace ssx::native
