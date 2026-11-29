// ssx - runtime D3D9 call trace for verifying static analysis and guiding HLE renderer design.

#pragma once

#include <rex/cvar.h>

REXCVAR_DECLARE(bool, ssx_d3d_trace);

namespace ssx {

// Called once during app setup (after cvars are initialized, before guest code runs)
// to prime the cached enabled flag.
void D3dTraceInit();

// Called from the existing sub_8233D770 (Swap) hook in src/overrides.cpp to mark
// frame boundaries and trigger periodic 10 s dumps to ssx_d3d_trace.txt.
void D3dTraceOnPresent();

// Called during app shutdown to flush the final ssx_d3d_trace.txt report.
void D3dTraceShutdown();

}  // namespace ssx
