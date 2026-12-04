# Native Renderer Design (`ssx`)

Design document for a native Vulkan D3D9 HLE renderer for the SSX (2012, Xbox 360) static recompilation.

> **Status:** Design complete; ready for M0 implementation.
> **Scope:** Game-specific native renderer coexisting with `rexgpu-xenos` behind a runtime switch. Items not yet verified against lifted code or hardware behavior are explicitly marked **[Unverified]**.

---

## 1. Summary & Non-Goals

### Summary
SSX currently runs through rexglue-sdk's Xenia-derived GPU plugin (`rexgpu-xenos`), which emulates the Xenos PM4 command processor, 10 MiB EDRAM, and 512 MiB physical GPU memory space. On Windows D3D12 this holds 120 fps at 1× (70–90 fps at 2× QHD with ROV), but on macOS (Vulkan via MoltenVK) Xenos emulation is severely bottlenecked by EDRAM transfers, lack of `sparseResidencyBuffer` (forcing a 512 MiB contiguous shared-memory buffer), and CPU/GPU synchronization overhead.

Static analysis of `default.xex` (`d3d9.lib` at `0x82320048`–`0x8235080F`) and a 49,659-frame runtime trace across menus and ~5 minutes of racing establish that SSX is a clean target for an UnleashedRecomp-style native D3D9 HLE renderer:
- **Zero live low-level escapes:** 0 hits across 36 monitored dead paths (`D3DCommandBuffer`, direct PM4, `MemExport`, dead shader loaders), 0 `BeginTiling`/`EndTiling`/`BeginZPass`/`EndZPass`, 0 `CreateQuery`, 0 `StateBlock`, 0 `DrawIndexedVerticesUP`, 0 `GpuBeginShaderConstantF`, 0 `SetPixelShaderConstantF`, 0 tessellation, 0 MRT (`RT[0]` only), and `expBias == 0` on all 1.95M `Resolve` calls.
- **Compact shader set:** 645 unique Xenos microcode programs across all 92 retail `.fxo` files (`bootcache.big` + `cache1.big`) plus 46 runtime-compiled Scaleform UI shaders.
- **High SDK reuse:** `rexruntime` already exports the Xenos texture layout/untiling math, guest memory translation/page watches, and the entire Vulkan device/presenter/ImGui stack.

By intercepting SSX's guest D3D9 draw, clear, resolve, constant, shader, resource, and swap calls and executing them directly on host Vulkan, we eliminate PM4 parsing, EDRAM emulation, and host-RAM resolve round-trips while unlocking clean resolution scaling (2×+) across Windows, macOS (MoltenVK), and Linux.

### Backend Choice: Vulkan First, D3D12 Never
- **Target API:** **Vulkan only** (Windows native Vulkan, Linux native Vulkan, macOS via MoltenVK).
- **D3D12 decision: Do not build a native D3D12 backend.**
  - Vulkan covers all three desktop platforms with a single graphics backend, including the primary performance bottleneck (macOS/MoltenVK) and Windows 2×+ scaling.
  - Windows already has a mature D3D12 reference path via `rexgpu-xenos` (120 fps at 1×, 70–90 fps at 2×).
  - Once PM4/EDRAM overhead is removed, Vulkan on Windows achieves full native performance; maintaining a second D3D12 native backend would double pipeline, barrier, and resource-cache maintenance for negligible gain.
  - If a Windows-only D3D12 native backend were ever reconsidered, `DxbcShaderTranslator(..., /*edram_rov_used=*/false)` already exists in `../rexglue-sdk` and shares the same hook boundary.

### Coexistence with `rexgpu-xenos`
- Both renderers coexist behind a runtime cvar: **`--ssx_renderer=xenos|native`** (default `xenos` until M3/M4 parity is validated).
- `rexgpu-xenos` remains unmodified as the **"golden" reference renderer** for A/B visual verification, bisecting bugs, and performance benchmarking.

### Non-Goals
- Building a general-purpose Xbox 360 D3D9 HLE reusable across arbitrary titles.
- Implementing Xenos features confirmed unused by SSX (`D3DCommandBuffer`, `MemExport`, tessellation, point sprites, triangle fans, line loops, rectangle lists, `StateBlock`, predicated tiling/ZPass, occlusion queries) unless a runtime trap proves otherwise.
- Rewriting or replacing `rexui`'s `VulkanPresenter`, swapchain management, or ImGui overlay stack.
- Redistributing any game assets, pre-translated shaders, or `.fxo` contents in the repository.

---

## 2. Architecture

### 2.1 Code Placement & SDK Boundary

All game-specific hook logic and the native Vulkan renderer live inside this repository under `src/native_renderer/`. The `../rexglue-sdk` repository stays game-agnostic.

#### SDK Packaging Analysis & Decision
In `../rexglue-sdk` v0.10.0, existing components are split across two DLLs:
- **`rexruntime` (already linked by `ssx`):** Exports `rexcore` (`xenos.cpp`, `pipeline/texture/{info,info_formats,extent,util,conversion}.cpp`), `rexui` (`VulkanProvider`, `VulkanDevice`, `VulkanPresenter`, `VulkanImmediateDrawer`, `VulkanUploadBufferPool`, `VulkanSubmissionTracker`, `SingleLayoutDescriptorSetPool`, `VulkanMoltenVK`, `ImGuiDrawer`), and `rexsystem` (`Runtime`, `Memory`, `IGraphicsSystem`, `XHostThread`, `xboxkrnl` `Vd*`).
- **`rexgpu-xenos` (runtime-loaded plugin, hidden visibility, never linked):** Contains `SpirvShaderTranslator`, `Shader`, `ucode.cpp`, `util/draw.cpp`, `VulkanTextureCache::kBestHostFormats`, `TextureCache::load_shader_info_`, and precompiled SPIR-V compute headers (`texture_load_*_cs.h`, `apply_gamma_*_cs.h`).

**Decision: Extract a small static library `rexshader` (exported as `rex::shader`) in `../rexglue-sdk` via `patches/rexglue-sdk-ssx-fixes.patch`**, rather than compiling `../rexglue-sdk/src/...` `.cpp` files directly into `ssx`.

Rationale:
1. `../rexglue-sdk/cmake/rexglue_install.cmake` **already installs** all `include/rex` headers and exports `SPIRV`, `glslang`, `MachineIndependent`, `GenericCodeGen`, `OSDependent`, `OGLCompiler`, `spirv-tools-headers`, and `xxhash` into `rexglueTargets.cmake`.
2. Extracting `rexshader` (~13 standalone `.cpp` files: `format/ucode.cpp`, `pipeline/shader/{shader,translator,translator_disasm,spirv,spirv_builder,spirv_translator*}.cpp`, `util/draw.cpp`, plus a small header exposing `kBestHostFormats` / `load_shader_info_` and installing `shaders/vulkan_spirv/{texture_load_*_cs.h,apply_gamma_*_cs.h}`) lets `ssx` link `rex::shader` cleanly through `find_package(rexglue)` with zero relative source-tree paths.
3. `rexgpu-xenos` simply links `rexshader` `PRIVATE`, keeping the golden xenos plugin behavior 100% identical and avoiding duplicate compilation or ODR mismatches.
4. Minor header decoupling required in `../rexglue-sdk`: `spirv_translator_rb.cpp` includes `render_target/cache.h` only for `kPSIColorFormatFlag` enum constants, and `translator.cpp` includes `graphics/flags.h` for dump/log cvars; splitting those small enum/flag definitions keeps `rexshader` completely independent of `CommandProcessor` and `RenderTargetCache`.

### 2.2 `IGraphicsSystem` Integration

We implement an in-process `ssx::native::NativeGraphicsSystem : public rex::system::IGraphicsSystem` and inject it from `SsxApp::OnPreSetup(rex::RuntimeConfig& config)` (`src/ssx_app.h`):

```cpp
// In SsxApp::OnPreSetup(rex::RuntimeConfig& config):
if (REXCVAR_GET(ssx_renderer) == "native") {
  config.gpu_plugin.clear();  // prevent ReXApp from loading rexgpu-xenos
  config.graphics = std::make_unique<ssx::native::NativeGraphicsSystem>();
}
```

Why in-process `IGraphicsSystem` beats the alternatives:
- **Zero DLL boundary:** `REX_HOOK_RAW` D3D hooks call directly into `NativeRenderer::Get()` with no cross-DLL ABI or `dynamic_cast`.
- **Single `VulkanDevice`:** `NativeGraphicsSystem::SetupPresentation()` creates `rex::ui::vulkan::VulkanProvider::Create(true, true)` and `VulkanPresenter` on the UI thread (mirroring `VulkanGraphicsSystem`). `ReXApp::SetupPresentation` automatically creates `VulkanImmediateDrawer` and attaches `ImGuiDrawer` (FPS overlay, F3/F4/console, letterboxing, FSR/CAS, MoltenVK surface management).
- **Avoids keeping `rexgpu-xenos` alive:** `VulkanPresenter::RefreshGuestOutput` strictly requires commands to execute on its own `VulkanDevice` queue 0; running a second `VkDevice` alongside `rexgpu-xenos` cannot interoperate on MoltenVK and wastes 512 MiB of VRAM.

### 2.3 Threading Model

- **Guest threading reality:** D3D9 enforces single-thread device ownership (`dev+11016`) via `AcquireThreadOwnership` (`0x823363E0`) / `ReleaseThreadOwnership` (`0x82336420`), called from 3 EA wrapper sites (`0x82FB55E8`, `0x82FB5518`, `0x82A7EC10`) — ~1.2×/frame steady state, spiking during asset loads. Background worker threads concurrently call resource lifecycle and fence queries (`CreateTexture`, `Create*Shader`, `VB_Lock`/`IB_Lock`, `D3DResource_Release`, `GetCurrentFence`, `IsFencePending`, `BlockOnFence`).
- **Host execution model — Decision: Record Vulkan commands inline on the owning guest render thread, guarded by a lightweight mutex for cross-thread resource/fence operations.**
  - Eliminates serializing ~1,000 draws and ~1,500 `GpuLoadShaderConstantF` constant blocks per frame across a lock-free command queue.
  - SSX's render thread (`vtable 0x82007738`) already runs asynchronously from simulation threads.
  - Queue 0 (`vulkan_device_->AcquireQueue(queue_family_graphics_compute(), 0)`) is only acquired on submission (`Swap` or mid-frame sync flush), cleanly serializing with `VulkanPresenter`'s UI thread submissions.
  - Background threads calling `Create*Shader`, `D3DResource_Release`, or `VB_Lock`/`IB_Lock` only mutate CPU-side maps / deferred-deletion queues (under `resource_mutex_`); actual `VkImage`/`VkBuffer` creation and destruction happen on the render thread when bound or at frame end.
  - *Escape hatch:* If M4 macOS profiling shows Vulkan command recording bottlenecks the guest render thread, the `NativeRenderer` interface cleanly accepts an asynchronous submit worker later without changing any hooks.

### 2.4 Presentation

Inside the `Swap` (`0x8233D770`) hook:
1. Extract `pFrontBuffer` (`r4`, a guest `D3DTexture*` whose `GPUTEXTURE_FETCH_CONSTANT` sits at `+28..+51`, verified from `sub_8233D770` `addi r4, r28, 28`).
2. Look up the frontbuffer's GPU-resident `VkImage` (populated by the preceding `1280×720` `Resolve` with `Flags = 0x300`), end any open render pass, and flush/submit the frame's primary `VkCommandBuffer` on queue 0.
3. Call `presenter_->RefreshGuestOutput(width, height, 16, 9, refresher)`:
   - `VulkanPresenter` manages a 3-slot mailbox of `GuestOutputImage` (`VK_FORMAT_A2B10G10R10_UNORM_PACK32`, usage `TRANSFER_SRC | SAMPLED | COLOR_ATTACHMENT | STORAGE` — **no `TRANSFER_DST_BIT`**, so `vkCmdBlitImage` is illegal).
   - Inside `refresher`, transition the mailbox image from `UNDEFINED` (or `SHADER_READ_ONLY_OPTIMAL` if `image_ever_written_previously()`) to `GENERAL`, dispatch a compute pass (reusing `apply_gamma_table_cs.h` / `apply_gamma_pwl_cs.h`, or a simple 1:1 copy+sRGB/gamma shader in M0–M1) writing via `imageStore`, transition to `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` (`STAGE_FRAGMENT_SHADER_BIT`, `ACCESS_SHADER_READ_BIT`), and submit on queue 0 before returning `true`.
   - `VulkanPresenter` signals its own submission fence on queue 0 and composites ImGui overlays.

### 2.5 VBlank, Interrupts, MMIO & Fence Plumbing

`NativeGraphicsSystem::SetupGuestGpu()` preserves the exact kernel-facing services that SSX's game loop and `d3d9.lib` initialization rely on — **without** a PM4 CommandProcessor thread:

1. **GPU MMIO (`0x7FC80000`–`0x7FCFFFFF`):** Registered via `memory_->AddVirtualMappedRange(...)` (ported from `../rexglue-sdk/src/graphics/graphics_system.cpp`):
   - Reads: `0x0F00` (`0x08100748`), `0x0F01` (`0x0000200E`), `0x194C` (`display_height`), `0x1951` (`1` = vblank), `0x1961` (`(display_width << 16) | display_height`).
   - Write `0x01C5` (`CP_RB_WPTR`): Immediately echoes `value` (byte-swapped) to `read_ptr_writeback_ptr_` (configured by `EnableReadPointerWriteBack`). This satisfies `Direct3D_CreateDevice` startup packets so `MakeSpace` (`0x8232BC40`) never stalls with `ERR[D3D]: The GPU is hung!`. After device init, any unexpected `CP_RB_WPTR` write increments a diagnostic counter and logs a one-shot warning so missed PM4-emitting APIs are caught immediately.
2. **VBlank worker (`XHostThread`):** Identical to `GraphicsSystem::SetupGuestGpu`, ticking at `VdQueryVideoMode().refresh_rate` Hz and invoking `DispatchInterruptCallback(0, 2)` (stored by `SetInterruptCallback` from `VdSetGraphicsInterruptCallback`). This preserves `SyncToPresentationInterval` (`0x8233D768`), `sub_8233C870` (hooked by `src/overrides.cpp`), and all frame-rate cvars (`--video_mode_refresh_rate`, `--ssx_present_interval`, `--ssx_render_fps`).
3. **Swap interrupt & vblank pacing:** On `Swap` (`0x8233D770`), `d3d9.lib` normally emits `PM4_XE_SWAP` + `PM4_INTERRUPT` (`source = 1`), which invokes `sub_8233C870` to schedule the flip on a guest vblank and unblock `SyncToPresentationInterval`. In native mode, after presenting to `VulkanPresenter`, our `Swap` hook drives the same guest swap-completion notification (either dispatching interrupt source `1` with the scheduled flip state or pacing directly against the vblank counter — **[Unverified]** exact handshake between `sub_8233D770`, `sub_8233C870`, and `sub_8233CA20`; verify first thing in M0).
4. **Host-backed fences:** A monotonic `uint32_t` fence counter (wrapping safely, matching D3D9's `dev+11036` / `*(uint32_t*)(dev+11024)`) maps each guest fence ID to a `VulkanSubmissionTracker` submission index:
   - `InsertFence` increments `current_fence_`, tags it with the next Vulkan submission index, updates `dev+11036`, and returns it.
   - `GetCurrentFence` returns `current_fence_`.
   - `IsFencePending(f)` polls `submission_tracker_.GetCompletedSubmission()` and updates `*(uint32_t*)(dev+11024)` so any unhooked internal D3D fence check sees accurate completion.
   - `BlockOnFence(f)` / `BlockUntilIdle()` / `Resource_BlockUntilNotBusy()` flushes pending commands if `f` has not been submitted yet, then calls `submission_tracker_.AwaitSubmissionCompletion(...)`.
   - `SignalAsyncResources` / `BlockOnAsyncResources` (called 1×/frame each in run2) synchronize via the same fence timeline without emitting `PM4_WAIT_REG_MEM` / `PM4_INDIRECT_BUFFER`.

---

## 3. Hook Boundary

### 3.1 Render & Sampler State Strategy: Shadow State Readback

**Decision: Do NOT hook the 134 split `SetRenderState_*` / `SetSamplerState_*` functions (`0x82320748`–`0x82322880`). Let them execute unmodified and read `D3DDevice`'s contiguous Xenos shadow register arrays at draw time.**

Verification of `sub_823358A0` (`DrawIndexedVertices`), `sub_82320748`, `sub_82322028`, `sub_82322A58`, and `sub_823204E8` against `../rexglue-sdk/include/rex/graphics/register_table.inc` shows that Xbox 360 `d3d9.lib` stores **raw big-endian Xenos GPU registers directly inside the 24,704-byte `D3DDevice` struct** in exact hardware register order:

| `D3DDevice` Byte Offset | Size | Xenos Register Block | Contents (verified from `sub_823358A0`) |
|---|---:|---|---|
| `+0` / `+8` / `+16` / `+24` / `+32` | 5×8 B | *(dirty bitmasks)* | VS float, PS float, state, fetch, bool/loop dirty masks |
| `+1152` (`0x480`) | 768 B | `0x4800` (`SQ_TEX_0..25` + `VF`) | 26 texture fetch constants (`24` B each, `+1152..1775`) + vertex fetch slots at `+1776..1919` (`1912 - stream*8`) |
| `+1920` (`0x780`) | 4096 B | `0x4000` (`SQ_ALU_CONST_VS`) | 256 × `vec4` VS float constants (unused by `GpuLoadShaderConstantF`) |
| `+6016` (`0x1780`) | 4096 B | `0x4400` (`SQ_ALU_CONST_PS`) | 256 × `vec4` PS float constants |
| `+10112` (`0x2780`) | 160 B | `0x4900` (`SQ_BOOL`/`SQ_LOOP`) | 8 bool dwords (`+10112` VS, `+10128` PS) + 32 loop dwords |
| `+10272` (`0x2820`) | 96 B | `0x2388` (`PA_CL_UCP_0..5`) | 6 × `vec4` user clip planes (flushed by `sub_8233E6A8`) |
| `+10368` (`0x2880`) | 76 B | `0x2000..0x200F` + `0x2081..0x2082` | `RB_SURFACE_INFO` (`+10368`), `RB_COLOR_INFO` (`+10372`), `RB_DEPTH_INFO` (`+10376`), `RB_COLOR1..3_INFO`, `PA_SC_SCREEN_SCISSOR_TL/BR`, `PA_SC_WINDOW_SCISSOR_TL/BR` (`+10436/+10440`) |
| `+10444` (`0x28CC`) | 84 B | `0x2100..0x2114` | `VGT_*_INDX`, `VGT_MULTI_PRIM_IB_RESET_INDX` (`+10456`), `RB_COLOR_MASK` (`+10460`), `RB_BLEND_RED..ALPHA` (`+10464..10476`), `RB_STENCILREFMASK_BF/FF` (`+10492/+10496`), `RB_ALPHA_REF` (`+10500`), `PA_CL_VPORT_XSCALE..ZOFFSET` (`+10504..10524`) |
| `+10528` (`0x2920`) | 20 B | `0x2180..0x2184` | `SQ_PROGRAM_CNTL`, `SQ_CONTEXT_MISC`, `SQ_INTERPOLATOR_CNTL`, `SQ_WRAPPING_0/1` |
| `+10548` (`0x2934`) | 48 B | `0x2200..0x220B` | `RB_DEPTHCONTROL` (`+10548`), `RB_BLENDCONTROL0` (`+10552`), `RB_COLORCONTROL` (`+10556`), `RB_HIZCONTROL`, `PA_CL_CLIP_CNTL` (`+10564`), `PA_SU_SC_MODE_CNTL` (`+10568`), `PA_CL_VTE_CNTL` (`+10572`), `RB_MODECONTROL`, `RB_BLENDCONTROL1..3` |
| `+10596` (`0x2964`) | 84 B | `0x2280..0x2294` | `PA_SU_POINT_*`, `VGT_OUTPUT_PATH_CNTL`, `VGT_HOS_*`, `PA_SC_VIZ_QUERY` |
| `+10680` (`0x29B8`) | 152 B | `0x2300..0x2325` | `PA_SC_AA_CONFIG`, `PA_SU_VTX_CNTL`, guardband, `PA_SC_AA_MASK`, `RB_COPY_*` |
| `+10832` (`0x2A50`) | 32 B | `0x2380..0x2387` | `PA_SU_POLY_OFFSET_FRONT/BACK_SCALE/OFFSET` |
| `+12240` / `+12812` | 4 B ea. | *(D3D pointers)* | Bound `D3DVertexDeclaration*`, `D3DIndexBuffer*` |
| `+12816..+12832` | 5×4 B | *(D3D pointers)* | Bound `RT[0..3]*` (`+12816..12828`), `DS*` (`+12832`), stream strides (`+12904`, 1 B/stream) |
| `+13024..+13064` | 44 B | *(D3D viewport/scissor)* | Raw viewport floats (`+13024..13048`), raw `D3DRECT` scissor (`+13052..13064`) |
| `+13068` / `+13072` | 2×4 B | *(D3D pointers)* | Bound `D3DPixelShader*`, `D3DVertexShader*` |

Why this strategy is decisive:
- All 134 split setters are tiny leaf functions (e.g. `sub_82320748` is 7 PPC instructions writing `dev+10568` and setting bit 6 in `dev+16`; `sub_82322028` patches the `xe_gpu_texture_fetch_t` filter bits directly at `dev + 1152 + sampler*24 + 12/16`). None emit PM4 packets.
- Letting them run avoids hooking ~260M+ calls per 5-minute run and lets us decode every Vulkan pipeline/dynamic state using `rex::graphics::reg::*` bitfield structs already in `../rexglue-sdk/include/rex/graphics/registers.h`.
- **Important ring-write catch (verified):** `SetScissorRect` (`0x82322A58`, 7.12M calls) updates `dev+13052..13064` and `dev+10436..10440` and then calls `sub_82320200`, which writes to the ring buffer (`MakeSpace`). Hooking **`sub_82320200`** to return immediately in native mode eliminates 7.12M ring writes while keeping `SetScissorRect` and `GetScissorRect` 100% functional! Conversely, `SetViewport` (`0x82322B78` → `sub_823204E8`, 5.61M calls) writes purely to `dev+13024..13048` and `dev+10504..10524` with zero ring writes and requires no hook.

### 3.2 Exact Guest Hook Table

In `xenos` mode, every hook reduces to a single relaxed atomic branch (`!g_native_enabled`) + tail call to `__imp__sub_*` (identical to `src/d3d_trace.cpp`). When `--ssx_d3d_trace` is also active, trace counters wrap the native dispatch cleanly.

| Category | Address | Guest Function | Run2 Calls | Native Mode Action | Key Args / Notes |
|---|---|---|---:|---|---|
| **Lifecycle** | `0x823361E0` | `Direct3D_CreateDevice` | 2 | **Run orig + notify** | Captures `pDevice` pointer (`*r9` / out param); syncs native init |
| | `0x82336358` | `Device_Release` | 1,940 | **Run orig** | Releases device on final refcount 0 |
| | `0x823363E0` / `0x82336420` | `Acquire` / `ReleaseThreadOwnership` | 61,335 / 61,334 | **Run orig + notify** | Tracks owning host thread for debug asserts |
| | `0x8233D770` | `Swap` | 49,659 | **Suppress PM4/VdSwap** | `r3=dev`, `r4=pFrontBuffer`; presents via `VulkanPresenter`, drives flip schedule & FPS stats |
| | `0x8233D768` | `SyncToPresentationInterval` | 49,659 | **Run orig** *(verify M0)* | Waits for vblank flip via `sub_8233CA20` |
| **Sync / Fences** | `0x8232C1D8` | `InsertFence` | 757,509 | **Suppress orig** | Advances host fence counter, writes `dev+11036`, returns fence in `r3` |
| | `0x8232C210` | `GetCurrentFence` | 1,997,083 | **Suppress orig** | Returns current host fence in `r3` |
| | `0x8232C258` | `BlockOnFence` | 27,051 | **Suppress orig** | `r3=fence`; flushes & awaits `VulkanSubmissionTracker` |
| | `0x8232C2C0` | `IsFencePending` | 654,467 | **Suppress orig** | `r3=fence`; polls `VulkanSubmissionTracker`, updates `*(dev+11024)` |
| | `0x8232C158` | `BlockUntilIdle` | 0 | **Suppress orig** | Flushes & waits for queue 0 idle |
| | `0x8232C350` / `0x8232C3B8` | `Resource_BlockUntilNotBusy` / `IsBusy` | 80 / 0 | **Suppress orig** | Checks/awaits resource fence at `r3+8` against host fence timeline |
| | `0x823365E0` / `0x82336940` | `BlockOn` / `SignalAsyncResources` | 43,977 / 43,977 | **Suppress orig** | Synchronizes via host fence timeline instead of `PM4_WAIT_REG_MEM` |
| | `0x82336430` | `FlushHiZStencil` | 111,178 | **Suppress orig (no-op)** | `r4=1` expands to `PM4_EVENT_WRITE` `TILE_FLUSH` (event 15), not a cull-mode toggle; no-op is safe because host render targets have no EDRAM tile cache (verified M3) |
| **RT / Clear / Resolve** | `0x823286F0` | `CreateRT` / `CreateDS` | 30 | **Run orig + register** | `r3=w, r4=h, r5=fmt, r6=msaa, r7=pParams`; records EDRAM surface metadata |
| | `0x82322EB8` | `SetRenderTarget` | 975,594 | **Run orig + mark dirty** | `r4=idx, r5=pSurface`; updates `dev+12816+4*idx` & `RB_COLOR_INFO` |
| | `0x82323250` | `SetDepthStencilSurface` | 923,097 | **Run orig + mark dirty** | `r4=pSurface`; updates `dev+12832` & `RB_DEPTH_INFO`/`RB_DEPTHCONTROL` |
| | `0x82320200` | *(internal scissor ring flush)* | (7.12M) | **Suppress orig (no-op)** | Suppresses ring write inside `SetScissorRect`; `dev+10436/10440` already updated |
| | `0x823347A0` / `0x82334860` | `Clear` / `ClearF` | 387,986 / 433,345 | **Suppress orig** | Issues Vulkan load-op clear or `vkCmdClearAttachments` on bound RT/DS |
| | `0x823418A8` | `Resolve` | 1,953,776 | **Suppress orig** | `r4=Flags, r5=pSrcRect, r6=pDestTex, r7=pDestPt, r8=Level, r9=Slice, r10=pClrCol, f1=ClrZ`; GPU-to-GPU resolve |
| **Draws** | `0x823358A0` | `DrawIndexedVertices` | 51,330,633 | **Suppress orig** | `r4=PrimType, r5=BaseVtx, r6=StartIdx, r7=IdxCount`; clears `dev+0..32` dirty masks |
| | `0x82335488` | `DrawVertices` | 1,155,959 | **Suppress orig** | `r4=PrimType, r5=StartVtx, r6=VtxCount` |
| | `0x82334E60` | `DrawVerticesUP` | 456,341 | **Suppress orig** | `r4=PrimType, r5=VtxCount, r6=pData, r7=Stride` |
| | `0x823353E8` | `DrawIndexedVerticesUP` | 0 | **Suppress + warn** | Defensive implementation or loud trap if ever hit |
| **Shaders & Input** | `0x8232D9A8` / `0x8232D5C8` | `CreateVertexShader` / `CreatePixelShader` | 872 / 829 | **Run orig + register** | `r3=pFunction`; indexes guest shader object → ucode + `XGMICROCODE` header + patch table. Header `+4`/`+8` = ucode blob offset/size; `+0x18` = offset of a program descriptor whose `+0`/`+4` give the Xenos program's offset/size inside the blob (non-zero when literal constants precede it, e.g. `0xC0`) |
| | `0x8232DE30` | `CreateVertexDeclaration` | 51 | **Run orig + register** | `r3=pElements` (`D3DVERTEXELEMENT9[]` terminated by stream `0xFF`); hashes & caches layout |
| | `0x8232DEB0` | `SetShaderGPRAllocation` | 908,583 | **Suppress orig (no-op)** | No-op on host GPU (prevents `SQ_GPR_MANAGEMENT` ring writes) |
| | `0x823439F0` | `SetPredication` | 49,659 | **Suppress orig** | Writes `PM4_SET_BIN_MASK_LO`; the live 1×/frame caller `sub_8233CA20` passes `r4=0` but native bypasses it; non-zero bin-mask callers (`sub_823443B0` BeginTiling, `sub_82A7EA98`) were never hit in race probes (verified M3) |
| **Constants** | `0x8234CA88` | `GpuLoadShaderConstantF` | 74,251,318 | **Suppress orig** | `r4=stage(0=VS,1=PS), r5=StartReg, r6=pData(VA), r7=Count`; byte-swap copy to host shadow bank |
| | `0x8234C9F8` | `GpuBeginShaderConstantF` | 0 | **Suppress + warn** | Fallback returns scratch VA committed before next draw |
| | `0x8232D170` / `0x8232D248` | `SetVertex` / `SetPixelShaderConstantF` | 1,960,988 / 0 | **Suppress orig** | `r4=StartReg, r5=pData, r6=Count`; byte-swap copy into same host shadow bank |
| **Resources & Locks** | `0x823285D0` | `CreateTexture` | 7 | **Run orig** | Textures are discovered lazily from fetch constants; orig allocates guest header/pages |
| | `0x823294C8` | `D3DResource_Release` | 337,815 | **Run orig + cleanup** | When guest refcount hits 0, schedules deferred cleanup of cached host handles |
| | `0x82329718` / `0x82329768` | `VB_Lock` (2 overloads) | 1,086,529 / 479,640 | **Run orig (suppress ring) + track** | Waits host fence if not `NOOVERWRITE`/`DISCARD`, records locked range (`pVB+24`, `pVB+28`) |
| | `0x823297B8` | `VB_Unlock` | 1,566,169 | **Run orig + mark dirty** | Marks VB dirty for upload to native VB heap on next draw |
| | `0x823298A8` / `0x823298F0` | `IB_Lock` / `IB_Unlock` | 1,621 / 1,621 | **Run orig (suppress ring) + mark dirty** | Same as VB; marks IB dirty for endian-swapped host IB upload |
| **Dead / Guarded** | `0x82343B60` / `0x82343ED8`, `0x823443B0` / `0x82344648`, `0x82323F70`, `0x823503B0..508`, `0x823374A0..9288` | `Begin/EndTiling`, `Begin/EndZPass`, `CreateQuery`, `StateBlock_*`, `CmdBuf_*` | **0** | **Trap + one-shot `REXLOG_ERROR`** | Confirmed 0 hits in run2; loud trap catches any unanticipated game mode |

*Note on `VB_Lock`/`IB_Lock` (`sub_82328E80`)*: Both lock functions call `sub_82328E80`, which waits on the resource's GPU fence and emits a `COHER_SIZE_HOST` cache-invalidate packet to the ring. In native mode, hooking `sub_82328E80` (or bypassing it in our `VB_Lock`/`IB_Lock` hooks) to wait on our host fence timeline instead avoids 1.57M ring-buffer writes while returning the exact guest virtual pointer `*(pRes + 24)` (`& ~3u` for VBs) that the game writes vertex/index data into. **[Unverified]** Exact `Flags` register and return-value convention of `sub_82328E80` across both `VB_Lock` overloads (`0x82329718` vs `0x82329768`) — verify in M1.

### 3.3 Constants Handling Details
- **Unified host float-constant shadow bank:** `float vs_float_consts_[256][4]` and `float ps_float_consts_[256][4]` with dirty flags.
- **`GpuLoadShaderConstantF` (`0x8234CA88`):** Verified from lifted code: `r4` is stage (`0 = VS`, `1 = PS`), `r5` is `StartRegister`, `r6` is guest virtual pointer `pConstantData`, `r7` is `Vector4fCount`. Because EA's `GpuConstantManager` writes constants before calling `GpuLoadShaderConstantF` and protects the backing arena with GPU fences, eager byte-swap copy into `vs_float_consts_` / `ps_float_consts_` via `rex::memory::GuestPtr` (which handles the `0xE0000000` +4 KiB physical offset on Windows/macOS) is safe, fast, and avoids keeping guest pointers alive.
- **`SetVertexShaderConstantF` / `SetPixelShaderConstantF`:** Write into the same host shadow bank so interleaved calls from Scaleform (`SetVertexShaderConstantF`) and EA's engine (`GpuLoadShaderConstantF`) compose in exact submission order.
- **Bool & Loop constants (`Set*ShaderConstantB/I`):** Left unhooked; originals update `dev+10112..10271` purely in guest memory. On draw, if `dev+32` (bool/loop dirty mask) is non-zero, read and byte-swap `dev+10112` (8 bool dwords + 32 loop dwords) directly into the per-draw `kConstantBufferBoolLoop` UBO and clear `dev+32`.
- **Upload packing:** Use `Shader::constant_register_map().GetPackedFloatConstantIndex(...)` when `!float_dynamic_addressing` so only the `vec4` registers actually referenced by the bound VS/PS are copied into `VulkanUploadBufferPool` per draw.

---

## 4. Resource Model

### 4.1 Textures

#### Lazy Discovery via Fetch Constants
`CreateTexture` (`0x823285D0`) fired only **7 times** in the entire 49,659-frame trace, despite the game shipping 2,747 `.xpr` and 2,971 `.dds` textures. EA's streamer allocates physical memory directly and fills `D3DTexture` headers in place (`XGSetTextureHeader`). Therefore:
- Textures are discovered **lazily at draw time** by inspecting the active 6-dword `xenos::xe_gpu_texture_fetch_t` slots in `D3DDevice` (`dev + 1152 + fetch_slot * 24`) referenced by `SpirvShader::GetTextureBindingsAfterTranslation()`.
- Cache key: `(base_address, mip_address, width, height, depth_or_slices, dimension, format, tiled, mip_min_level, mip_max_level, is_gpu_resident)`.

#### CPU-Sourced Textures (Untiling & Upload)
1. Parse layout with `rex::graphics::texture_util::GetSubresourcesFromFetchConstant` and `GetGuestTextureLayout` (already in `rexruntime`).
2. Map `xenos::TextureFormat` → `{VkFormat, LoadShaderIndex, host_swizzle}` via the extracted `kBestHostFormats` table (with MoltenVK capability fallbacks, e.g., `R16G16B16A16_UNORM`/`SNORM` → `R16G16B16A16_SFLOAT` if linear filtering is unsupported).
3. Copy raw guest bytes from `memory_->TranslatePhysical(base_page << 12)` (and `mip_page << 12`) into a `VulkanUploadBufferPool` staging buffer.
4. Dispatch the matching precompiled `texture_load_*_cs.h` compute shader (`set=0, binding=0` linear destination SSBO; `set=1, binding=0` guest source SSBO; 40-byte `LoadConstants` push constants) — handles **2D, 2D Array, Cube, and 3D tiled layouts**, packed mip tails, endian swaps, and `CTX1`/`DXT3A`/`DXT5A`/`16_16_16_16_EXPAND`/`10_11_11` conversions identically to `rexgpu-xenos`.
5. Issue `vkCmdCopyBufferToImage` into the cached `VkImage` and transition to `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`.

#### CPU Write Invalidation
- Build a ~150-line `PhysicalRangeWatcher` on `rex::memory::Memory::RegisterPhysicalMemoryInvalidationCallback` + `EnablePhysicalMemoryAccessCallbacks` (already in `rexruntime`).
- Register watches **only** on CPU-sourced textures (and unlocked static VBs/IBs) so streamed `.xpr`/`.dds` overwrites automatically mark affected cache entries dirty without polling or hashing every draw.
- A watched write doesn't always mean the texture bytes changed (row padding, neighbouring allocations in the same watch block, or the guest regenerating identical data — SSX rewrites its 32×32×32 linear 3D LUT volumes every frame). Before re-uploading a dirty entry, hash the base + mip extents and skip the upload if the fingerprint matches the last upload (`identical_skips` in `--ssx_native_texture_stats`, reported in the `TextureManager summary`).
- Fetch/layout diagnostics log the dimension, depth and pitch next to the guest extent, because a linear 3D volume's pitch-aligned extent (e.g. 32×32×32 `k_8_8_8_8` = 256 KiB with 256-byte rows) is not an oversized 2D texture. A one-time warning fires if `texture_util::GetGuestTextureLayout` returns a base/mip extent far beyond the pitch-, tile- and depth-aligned upper bound.
- **Never** watch GPU-resident resolve target addresses — the game never CPU-writes into live resolve targets, avoiding spurious page faults.
- On macOS ARM64 (16 KiB host pages), align/coalesce watch ranges to host page granularity and monitor fault rate via a debug counter.

#### GPU-Resident Textures (Resolve Targets)
- When `Resolve` targets a guest texture's `base_address`, the texture cache promotes that key to `kGpuResident` backed by a `VkImage` created with `SAMPLED_BIT | TRANSFER_DST_BIT | TRANSFER_SRC_BIT | STORAGE_BIT | COLOR_ATTACHMENT_BIT` (as supported by format).
- Subsequent `SetTexture` + `Draw*` calls bind this GPU-resident `VkImageView` directly — **zero readback to guest RAM and zero untiling**.
- Signed/unsigned view compatibility (e.g. `16_16_16_16_EXPAND` / `16_16_16_16_FLOAT` with `sign=1`) is handled via `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` views and `SystemConstants::texture_swizzled_signs` (computed via `texture_util::SwizzleSigns`).

### 4.2 Vertex & Index Buffers

#### Native VB Heap (`xe_shared_memory` Trick)
Unmodified `SpirvShaderTranslator` compiles every Xenos `vfetch` into SSBO dword loads from `set = 0, binding = 0` (`xe_shared_memory`), computing `dword_addr = (fetch_word_0 >> 2) + index * stride + offset` and applying `fetch_word_1 & 0b11` endian swap in-shader.

Instead of mirroring 512 MiB of guest RAM (which fails `sparseResidencyBuffer` on MoltenVK):
- Allocate a **compact native VB heap** (`VkBuffer`, e.g., **128 MiB** initial size, `STORAGE_BUFFER | TRANSFER_DST`, VMA-allocated) and bind it to `set = 0, binding = 0` (`xe_shared_memory`).
- Reserve the top **16 MiB** as a per-frame ring buffer for `DrawVerticesUP` (`0x82334E60`, max 10/frame) and transient dynamic VBs; suballocate the remaining **112 MiB** (via `o1heap` or VMA virtual allocator, 256-byte aligned) for persistent VBs keyed by guest physical address (`*(pVB + 24) & ~3u`, size `*(pVB + 28) & 0x3FFFFFC`).
- Dirty tracking: `VB_Unlock` marks locked VBs dirty (zero page watches for ~1.57M lock/unlock calls!); static streamed VBs never locked via `VB_Lock` are watched via `PhysicalRangeWatcher`.
- On draw, upload dirty VBs (raw guest bytes, no CPU format conversion needed!) and write `(vb_heap_offset + stream_byte_offset)` into `XeFetchConstants` word 0 for each active stream (`95 - stream`). `SpirvShaderTranslator` automatically decodes every Xenos vertex format (`2_10_10_10`, `10_11_11`, `11_11_10`, `16_16_FLOAT`, `exp_adjust`, endianness) with **zero translator modifications**.

#### Index Buffers
- Keyed by guest physical address (`*(pIB + 24)`), format (16-bit vs 32-bit from `D3DIndexBuffer` header), and size (`*(pIB + 28)`).
- Dirty tracking via `IB_Unlock` + `PhysicalRangeWatcher` for unlocked static IBs.
- On upload, byte-swap indices on CPU using `rex::memory::copy_and_swap_16/32_unaligned` (masking 32-bit indices to 24 bits except restart `0xFFFFFFFF`) into host `VK_BUFFER_USAGE_INDEX_BUFFER_BIT` buffers.

### 4.3 Render Targets, Depth/Stencil & EDRAM Aliasing

#### Observed Runtime Surface Inventory (`ssx_d3d_trace_run2.txt`, 30 surfaces total)
All runtime draws target **`RT[0]` only** (0 binds to `RT[1..3]`).

| Guest Format | Observed Dimensions & MSAA | Host `VkFormat` | Notes |
|---|---|---|---|
| `8_8_8_8` (`6`, 15 surfaces) | `1280×720`, `1120×584`, `1024×1024`, `800×480`, `560×292`, `480×270`, `280×146`, `128×128`, `16×16` (all 1×) | `VK_FORMAT_R8G8B8A8_UNORM` | Set `kSysFlag_ConvertColor0ToGamma` only if `k_8_8_8_8_GAMMA_EDRAM` is set in `RB_COLOR_INFO`; verify BGRA vs RGBA channel order in M1 |
| `2_10_10_10_FLOAT_EDRAM` (`63`, 2 surfaces) | `1120×584` (1×), `560×292` (4× MSAA) | `VK_FORMAT_R16G16B16A16_SFLOAT` | Xenos 7e3 (`[0, 32)`) fits losslessly in FP16; clamp `< 0` in resolve if any shader emits negatives |
| `16_16_FLOAT` (`31`, 1 surface) | `280×146` (1×) | `VK_FORMAT_R16G16_SFLOAT` | Direct 1:1 match |
| `24_8_FLOAT` (`23`, 10 surfaces) | `1280×720`, `1120×584`, `1024×1024`, `560×292` (1× & 4× MSAA), `128×128` | `VK_FORMAT_D32_SFLOAT_S8_UINT` | Preserves full 20e4 float24 precision and avoids 24-bit UNORM banding |
| `24_8` (`22`, 2 surfaces) | `128×128` (1×) | `VK_FORMAT_D32_SFLOAT_S8_UINT` | Universal on Vulkan + MoltenVK; depth bias scaled appropriately |

#### Keying & EDRAM Aliasing Rules
23 of 30 `CreateRT`/`CreateDS` calls pass explicit `D3DSURFACE_PARAMETERS::Base` tile offsets, reusing EDRAM tiles across passes.
- **Key:** `(edram_base_tiles, edram_pitch_tiles, msaa_samples, host_format, scaled_width, scaled_height)` derived from `RB_SURFACE_INFO` (`dev+10368`), `RB_COLOR_INFO` (`dev+10372`), and `RB_DEPTH_INFO` (`dev+10376`).
- **Same key:** Reuse the exact `VkImage` (preserves contents across `SetRenderTarget` switches without a clear).
- **EDRAM tile range tracker and ownership transfers (`RenderTargetManager`):** Each bound color/depth target computes its circular 2048-tile EDRAM range `[base, base + tiles)` (`80×16` samples = 5120 bytes per tile via `GetSurfacePitchTiles`; halved X tile span at 64 bpp), and `edram_tiles_[2048]` tracks the most recent writing target per tile. When a draw, partial clear, or resolve touches tiles more recently written by a different target layout, `RenderTargetManager` classifies the overlap, logs each distinct `(src → dst)` pair once (`INFO` when handled, `WARN` when unhandled), and prints per-pair counts alongside the resolve summary at shutdown. Handled transfers (enabled by default via `--ssx_native_edram_transfers=true`) copy overlapping tile contents between host images on first use before the pass opens or resolves: color/depth 1×↔4×/2× MSAA sample remapping (including 8-bit stencil copies via bit-masked passes when stencil was written) and same-layout 32-bpp color bit-reinterpretation (`k_8_8_8_8` ↔ `k_2_10_10_10_FLOAT` etc.). Cross-pitch, color↔depth, and 64↔32 bpp overlaps are left as one-time warnings. `Resolve` also retains the direct 2:1 downsample blit (`FindNewerColorAlias`) when resolving a 4× MSAA surface written through a 1× color surface at the same base and pitch.
- **Deferred render-pass begin:** Record `Clear`/`ClearF` requests as pending load-op clears (`LOAD_OP_CLEAR`) when no render pass is active; open the `VkRenderPass` lazily on the first `Draw*` (or execute a clear-only pass if `Resolve` arrives before any draw). Mid-pass or partial-rect clears use `vkCmdClearAttachments`.

### 4.4 Resolve (`0x823418A8`, ~40/frame)

All 1.95M `Resolve` calls in run2 have `pParameters == NULL` and `expBias == 0`, with 3 flag values: `0x00000000` (color RT0), `0x00000004` (depth/stencil), and `0x00000300` (1×/frame frontbuffer resolve into `1280×720 8_8_8_8` — **[Unverified]** confirm bits 8–9 meaning in `sub_823407C8`).

| Resolve Path (observed in run2) | Source (Bound RT/DS) | Destination Texture (`r6`, `r8`, `r9`) | Host Vulkan Implementation |
|---|---|---|---|
| **Color 2D (1× MSAA, level 0–8)** | `8_8_8_8`, `7e3` (`RGBA16F`), `16_16_FLOAT` | `2D 8_8_8_8`, `16_16_16_16_FLOAT`, `16_16_16_16_EXPAND`, `16`, `8_8` (mip levels `0..8`) | `vkCmdCopyImage` / `vkCmdBlitImage` when formats match and `expBias == 0`; dedicated resolve compute shader for `16_16_16_16_EXPAND` (signed bias/expand), `R16`/`R8G8` channel swizzles, or `expBias != 0`. Honor `pSourceRect` (`r5`) and `pDestPoint` (`r7`). |
| **4× MSAA Color Resolve** | `560×292 4×MSAA 7e3` (`RGBA16F`) | `560×292 16_16_16_16_EXPAND` / `RGBA16F` | Tiny 4-sample resolve compute shader (supports format conversion + `sign=1` expand + sample-select `Flags` bits 4–6 in one pass; `vkCmdResolveImage` when exact format match). |
| **Depth Resolve (`Flags = 0x4`)** | `24_8_FLOAT` (`D32F_S8`, 1× or 4× MSAA) | `2D 24_8_FLOAT` (`VK_FORMAT_R32_SFLOAT`): `1024×3072` (3-cascade shadow atlas), `1120×584`, `560×292`, `128×128` | Compute/fragment shader sampling `VK_IMAGE_ASPECT_DEPTH_BIT` (sample 0 or per `Flags` bits 4–6 for 4× MSAA) into the `pDestPoint` sub-rect of destination `R32_SFLOAT` texture. Un-scales `* 2.0` if `kFloat24*` depth remapping is enabled. |
| **3D Volume Slice Resolve (Snow Trail)** | `128×128 1× 8_8_8_8` | `3D 8_8_8_8 128×128×256` (`DestSliceOrFace` `r9` in `0..255`, ~3/frame) | Direct GPU copy/blit into slice `z = r9` of the GPU-resident `VK_IMAGE_TYPE_3D` image (`dstOffsets.z = [r9, r9+1]`). Eliminates full/partial 3D volume texture reloads. |
| **Frontbuffer Resolve (`Flags = 0x300`)** | `1280×720` `8_8_8_8` | `2D 8_8_8_8 1280×720` | Direct GPU copy into frontbuffer `VkImage` consumed by `Swap` (`0x8233D770`). |

If `clearC` (`(Flags >> 14) & 1`) or `clearDS` (`(Flags >> 15) & 1`) is set, clear the source RT/DS using `pClearColor`/`ClearZ`/`ClearStencil` immediately after the resolve copy.

### 4.5 Resolution Scaling (`--ssx_resolution_scale=N`)

- **Scaling heuristic:** Multiply width and height by `S` (`S = 1, 2, 3, ...`) for screen-proportional render targets and their resolved textures: `1280×720`, `1120×584`, `560×292`, `280×146`, `800×480`, `480×270` (i.e., 2D color/depth targets with non-power-of-two widescreen dimensions or `>= 280×146` and aspect ratio `~1.6–2.0`).
- **Keep at 1×:** World-space fixed textures (`128×128×256` 3D snow trail, `128×128` utility/displacement targets, `16×16` luminance reduction). Shadow maps (`1024×1024` / `1024×3072`) default to 1× and can optionally scale via a separate `--ssx_shadow_scale` knob in M4.
- **Shader & state plumbing:**
  - Construct `SpirvShaderTranslator` with `(scale_x = S, scale_y = S)` so `VPOS`/`gl_FragCoord` and scaled texture fetches match guest pixel coordinates.
  - Set bit `slot` in `SystemConstants::textures_resolution_scaled` whenever a bound texture is scaled.
  - Scale Vulkan viewport, scissor, and `Resolve` `pSourceRect`/`pDestPoint` by the target's scale factor; resolve from a scaled RT into a 1× texture (e.g., `280×146` → `16×16` luminance) downsamples cleanly via linear `vkCmdBlitImage`.
  - Pass `(1280 * S, 720 * S)` to `VulkanPresenter::RefreshGuestOutput`.

---

## 5. Shaders & Pipeline Cache

### 5.1 Standalone `SpirvShaderTranslator` & XDK Vertex-Decl Patching

We instantiate `rex::graphics::SpirvShaderTranslator` from `rex::shader` with:
```cpp
SpirvShaderTranslator translator(
    SpirvShaderTranslator::Features(vulkan_device),
    /*native_2x_msaa_with_attachments=*/false,
    /*native_2x_msaa_no_attachments=*/false,
    /*edram_fragment_shader_interlock=*/false,
    scale_x, scale_y);
```
With `edram_fragment_shader_interlock = false`, the translator emits standard `layout(location = 0..3) out vec4`, hardware depth/stencil, alpha test, alpha-to-coverage, `color_exp_bias`, and optional PWL gamma conversion — with **no `SPV_EXT_fragment_shader_interlock` and no `xe_edram` SSBO**, making it 100% MoltenVK-compatible.

#### Critical XDK Vertex-Declaration Patching (`sub_8233F710`)
Spot-checking `sub_8233F710` (called inside `DrawIndexedVertices`) confirmed that Xbox 360 `d3d9.lib` **patches vertex-shader `vfetch` microcode** at draw time using the bound `D3DVertexDeclaration` (`dev+12240`) and stream strides (`dev+12904`) via `sub_8233F3C0` / `sub_8233F520` / `sub_8233F5D0` before uploading to Xenos, and writes the combined `SQ_PROGRAM_CNTL` (`dev+10528`), `SQ_CONTEXT_MISC` (`dev+10532`), and `SQ_INTERPOLATOR_CNTL` (`dev+10536`).

Because we suppress `Draw*` (including `sub_8233F710`):
- **Action required in M1:** Implement a host `PatchVertexShaderMicrocode(vs_container, vdecl, stream_strides)` helper mirroring `sub_8233F3C0`/`sub_8233F520`/`sub_8233F5D0` **[Unverified: exact byte layout of XDK's VS patch table — extract from those 3 functions at start of M1]** to produce the final patched Xenos VS microcode prior to `SpirvShader::AnalyzeUcode()`.
- **VS cache key:** `(raw_vs_ucode_hash, vdecl_hash, active_stream_strides_hash, vs_modification)`.
- **Scaleform inline `asm { vfetch }` shaders** may carry pre-baked `vfetch` instructions with an empty patch table; `PatchVertexShaderMicrocode` handles empty patch tables as a pass-through.

### 5.2 Synthesizing `SpirvShaderTranslator::Modification`

| Stage | Field | Synthesis Source in SSX Native Renderer |
|---|---|---|
| **VS** | `interpolator_mask` (16b) | `vs.writes_interpolators() & ps_input_mask` (from PS `XGMICROCODE` header / `ps.GetInterpolatorInputMask`) |
| **VS** | `dynamic_addressable_register_count` (8b) | `vs.GetDynamicAddressableRegisterCount(vs_num_reg)` (`vs_num_reg` from VS `XGMICROCODE` header) |
| **VS** | `host_vertex_shader_type` (4b) | Always `Shader::HostVertexShaderType::kVertex` (0 tessellation, 0 point sprites, 0 rect lists) |
| **VS** | `user_clip_plane_count` (3b), `user_clip_plane_cull` (1b) | From `PA_CL_CLIP_CNTL` (`dev+10564`) + `vulkan_device->properties().shaderClipDistance/CullDistance` |
| **VS** | `vertex_kill_and`, `output_point_parameters`, `point_ps_ucp_mode`, `tessellation_mode` | `0` (check `vs.writes_point_size_edge_flag_kill_vertex() & 0b100` for `vertex_kill_and`) |
| **PS** | `interpolator_mask` (16b) | Identical to VS `interpolator_mask` |
| **PS** | `interpolators_centroid` (16b) | `interpolator_mask & ~xenos::GetInterpolatorSamplingPattern(msaa, sc_sample_cntl, sampling_pattern)` (from `RB_SURFACE_INFO` & PS header; `0` when 1× MSAA) |
| **PS** | `dynamic_addressable_register_count` (8b) | `ps.GetDynamicAddressableRegisterCount(ps_num_reg)` |
| **PS** | `param_gen_enable` (1b), `param_gen_interpolator` (4b), `param_gen_point` (1b) | From PS `XGMICROCODE` header (`VPOS`/`VFACE`); `param_gen_point = 0` |
| **PS** | `depth_stencil_mode` (3b) | `kEarlyHint` if `ps.implicit_early_z_write_allowed()` and alpha-test/A2C disabled; else `kNoModifiers`. Gate `kFloat24Truncating`/`kFloat24Rounding` behind a debug cvar and enable only if `D24FS8` depth invariance issues appear in M2/M3. |

### 5.3 Pipeline Cache, Descriptors & Quad Lists

- **Descriptor Sets (4 sets, matching `SpirvShaderTranslator::DescriptorSet`):**
  - **Set 0:** Native VB heap (`xe_shared_memory`, 1 storage buffer; no `xe_edram`). Bound once per command buffer.
  - **Set 1:** 5 `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC` bindings (`SystemConstants`, `FloatVS`, `FloatPS`, `BoolLoop`, `Fetch`) pointing into `VulkanUploadBufferPool`. One descriptor set per frame; per-draw updates pass only 5 dynamic byte offsets to `vkCmdBindDescriptorSets`.
  - **Set 2 (VS) & Set 3 (PS):** `SampledImage` bindings `0..T-1` followed by `Sampler` bindings `T..T+S-1` per `SpirvShader::GetTextureBindingsAfterTranslation()` / `GetSamplerBindingsAfterTranslation()`, allocated via `SingleLayoutDescriptorSetPool` and cached per frame by `(layout, image_versions[], sampler_keys[])`.
- **Graphics Pipeline Cache Key:**
  - `(vs_spirv_key, ps_spirv_key, topology, prim_restart, polygon_mode, cull_mode, front_face, depth_bias_enable, depth_test/write/compare, stencil_enable/ops, blend_state_rt0, color_write_mask_rt0, rt0_format, ds_format, msaa_samples, render_pass_compat_key)`.
  - Dynamic states: `VIEWPORT`, `SCISSOR`, `BLEND_CONSTANTS`, `DEPTH_BIAS`, `STENCIL_COMPARE_MASK`, `STENCIL_WRITE_MASK`, `STENCIL_REFERENCE`.
  - Persisted via `VkPipelineCache` under `cache_root` (`InitializeShaderStorage`); see §5.4 for the
    implemented record / pre-warm cache.
- **Quad Lists (`QUADLIST`, prim type 13 — 853K draws in run2):**
  - Non-indexed (`DrawVertices` / `DrawVerticesUP`): bind a single pre-baked static `uint16_t` quad-to-triangle index buffer (`0,1,2, 0,2,3, ...` for 65,536 vertices, 192 KiB) and issue `vkCmdDrawIndexed((vtx_count / 4) * 6, 1, 0, start_vtx, 0)` using `VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST`.
  - Indexed (`DrawIndexedVertices`): expand each 4-index quad `(i0,i1,i2,i3)` → `(i0,i1,i2, i0,i2,i3)` into a per-frame scratch index buffer (`VulkanUploadBufferPool`) while byte-swapping.
  - `TRIANGLESTRIP` primitive restart: enable `primitiveRestartEnable` when `PA_SU_SC_MODE_CNTL::multi_prim_ib_ena` is set (`VGT_MULTI_PRIM_IB_RESET_INDX` at `dev+10456`; normalize non-`0xFFFF`/`0xFFFFFFFF` reset indices if ever seen).

### 5.4 Offline Pre-Warm & Scaleform Runtime Shaders
- **Runtime path (M1+):** Analyze microcode on `CreateVertexShader`/`CreatePixelShader`, translate SPIR-V on first draw with a new `(vdecl, mod)`. With only ~691 total unique programs (645 `.fxo` + 46 Scaleform), cold translation is small.
- **Implemented (M4): record-and-replay cache (`shader_storage.{h,cpp}`, `--ssx_native_shader_cache`,
  default on).** Instead of extracting `.fxo` containers, the draw path records what it actually
  used, and the next start replays it:
  - `shaders.bin`: per (stage, resolution scale, ucode hash) the host-endian microcode *after* the
    host vfetch / interpolator patching (what `SpirvShader` analyzes) plus every
    `SpirvShaderTranslator::Modification` value translated for it, and every pipeline the draw
    path created as a `StablePipelineKey` (VS/PS SPIR-V XXH3 hashes, `LayoutKey` binding counts,
    `PipelineKey` state bits without the per-run module/layout IDs) tagged with its scale. No
    SPIR-V or driver data is stored, so the file is GPU-independent; header = magic, format
    version, `XXH3(REXGLUE_VERSION_STRING)` build key, counts, payload size + XXH3. Any mismatch
    or failed bounds check discards the whole file (it is rewritten at the next save).
  - `pipelines.vkc`: `vkGetPipelineCacheData` output behind a header with vendorID, deviceID,
    driverVersion, `pipelineCacheUUID` and XXH3; the embedded `VkPipelineCacheHeaderVersionOne`
    must match too. Seeds the `VkPipelineCache` that every `vkCreateGraphicsPipelines` uses.
  - Directory: `--ssx_native_shader_cache_dir`, default `<cache_root>/native_vulkan` (SDK
    `cache_root` = `<user data>/cache`, i.e. `Documents/ssx/cache` on Windows,
    `~/.local/share/ssx/cache` elsewhere): user-writable on every platform (unlike an app
    bundle or a read-only install next to the exe), outside the git tree, and already where the
    xenos plugin keeps its shader storage.
  - Threading: `NativeGraphicsSystem::InitializeShaderStorage` (called by the SDK before the
    guest's main thread is resumed) loads both files under `gpu_mutex_`, then a pre-warm thread
    runs `min(4, cores/2)` workers. Phase 1 re-translates the recorded shaders with per-worker
    `SpirvShaderTranslator`s (same features / scale) and hands each analyzed `SpirvShader` + SPIR-V
    to `ShaderManager::AdoptPrewarmedShader` (inserted under the ShaderManager mutex; an entry the
    draw path created first only gets the missing modifications). Phase 2 creates temporary
    shader modules and the recorded pipelines with pre-warm-owned (identically defined, hence
    compatible) pipeline layouts into `PipelineCache`'s `prewarmed_` map (own mutex). On a
    `pipelines_` miss, `GetPipeline` looks up the `StablePipelineKey` there and adopts the
    pipeline; otherwise it creates it synchronously as before, so a draw never waits for the
    workers (seen under the validation layer, where the pre-warm takes ~340 ms: one pipeline
    was created synchronously in 0.3 ms). Records whose SPIR-V no longer reproduces
    (translator change) are dropped. `GetShaderModuleId` de-duplicates modules by SPIR-V
    hash: identical SPIR-V produced by different patched VS variants otherwise got two module
    IDs, i.e. two `PipelineKey`s for one `StablePipelineKey`, and the second one re-created the
    pipeline after the first adopted the pre-warmed one (10 of 20 warm-race creations before
    the fix).
  - Saves: atomically (temp + rename) every 30 s when new records exist, and from
    `NativeRenderer::FlushForExit` (window close / automation close; the SDK's close path
    hard-exits without running `Shutdown`).
  - Measured (RTX 4070, 1x unless noted, final build; the m2 cold row is the corrupted-cache run, `--ssx_native_perf_stats` `create ...` line and the shutdown
    `creation summary`; guest-thread work):

    | Run | Translations | Shader modules | Pipelines | Worst frame / frames > 20 ms | Notes |
    |---|---|---|---|---|---|
    | `m2_checkpoints` cold | 103 (30.5 ms) | 82 (0.9 ms) | 72 (75.0 ms) | 108.8 ms / 19 | cache written: 38 KiB + 2.0 MiB VkPipelineCache |
    | `m2_checkpoints` warm | 0 | 82 (0.9 ms) | 0 | 95.9 ms / 16 | pre-warm 32.7 ms (255 shaders, 153 pipelines) |
    | `race_start` cold | 255 (88.7 ms) | 193 (2.3 ms) | 153 (205.2 ms) | 103.9 ms / 62 | peak-map load: 62.8 / 54.4 ms frames with ~40 ms creation each |
    | `race_start` warm | 0 | 193 (2.6 ms) | 0 | 110.5 ms / 39 | pre-warm 35.4 ms (24.6 ms translation, 10.8 ms pipelines) |
    | `m2_checkpoints` 1440p cold | 103 (32.1 ms) | 82 (0.8 ms) | 72 (75.9 ms) | 117.3 ms / 16 | scale-2 records |
    | `m2_checkpoints` 1440p warm | 0 | 82 (0.9 ms) | 0 | 109.2 ms / 21 | pre-warm 14.3 ms |

    The cold race's peak-map frames are gone warm; the remaining 80-114 ms frames (boot,
    menu/region loads) contain no creation work and appear in cold and warm runs alike. Each
    record carries its resolution scale: a 1440p run with only a 1x cache reuses just the 1x
    utility translations (2 translations / 12 pipelines) and appends its scale-2 records; a 1x
    run skips scale-2 records. Startup cost: loading 6 MiB takes ~6 ms before the guest starts,
    the pre-warm then runs in the background while the game boots. A truncated `shaders.bin` and
    a `pipelines.vkc` with one flipped byte are rejected ("truncated payload", "checksum
    mismatch"), the run proceeds cold and the files are rewritten. Warm `m2_checkpoints` vs the
    xenos golden shots: SSIM 0.981-0.996; a warm run with `--vulkan_validation_enabled=true` only
    reports the known VUID-vkQueueSubmit-pSignalSemaphores-00067 / ShaderOutputNotConsumed
    messages. NVIDIA's driver keeps its own shader disk cache, so cold pipeline creation here
    (~1.3 ms each) is already partly warm; on MoltenVK (MSL conversion + Metal pipeline compile
    per pipeline) the cold cost and therefore the gain are expected to be much larger.
- **Optional pre-warm pass (M4):** A lightweight startup/CLI pre-warmer reads the user's own `game/bootcache.big` and `game/cache1.big` (`EBv3` + `chunklzx` via `libmspack`, already linked in `rexruntime`), extracts the 92 retail `RNAFX` `.fxo` containers, deduplicates the 645 core microcode blobs (stripping the 12-byte `"NJ"` UPDB trailer), and pre-translates all 433 pixel shaders on background threads during boot so in-race compilation stutters are zero.
- **Scaleform UI (46 shaders):** Flows through the exact same `CreateVertexShader`/`CreatePixelShader` hooks after guest `D3DXCompileShader` (`0x827D5EF8`) produces standard Xenos microcode blobs — no separate HLSL compiler required.

---

## 6. Milestones

Each milestone is independently buildable, runnable, and gated by concrete exit criteria while preserving `--ssx_renderer=xenos`.

### M0 — Infrastructure, Mode Switch & Blank Present
- **Goal:** Run SSX to the title screen with `NativeGraphicsSystem` active, no `rexgpu-xenos` loaded, presenting a solid clear color through `VulkanPresenter` with working audio, input, and ImGui FPS overlay.
- **SDK patch (`../rexglue-sdk`):**
  - Extract static library `rexshader` (`rex::shader`) in `src/graphics/CMakeLists.txt` and add to `REXGLUE_INSTALL_TARGETS` in `cmake/rexglue_install.cmake`; install `texture_load_*_cs.h` and `apply_gamma_*_cs.h` headers; expose `kBestHostFormats` and `load_shader_info_`.
- **Files / Classes to create in `ssx`:**
  - `src/native_renderer/native_graphics_system.h/.cpp` — `NativeGraphicsSystem : public rex::system::IGraphicsSystem` (`VulkanProvider`, `VulkanPresenter`, MMIO `0x7FC80000`, `CP_RB_WPTR` echo, VBlank `XHostThread`).
  - `src/native_renderer/native_renderer.h/.cpp` — singleton coordinator, frame lifecycle, `VulkanSubmissionTracker`, fence timeline, stub draw/clear/resolve, `Swap` clear-color compute write to `VulkanPresenter::RefreshGuestOutput`.
  - `src/native_renderer/d3d_hooks.cpp` — mode switch cvar `--ssx_renderer=xenos|native` and hook routing; wire `SsxApp::OnPreSetup` in `src/ssx_app.h`.
- **Hooks active:** `Direct3D_CreateDevice`, `Swap`, `InsertFence`, `GetCurrentFence`, `BlockOnFence`, `IsFencePending`, `BlockUntilIdle`, `Resource_BlockUntilNotBusy`, `BlockOnAsyncResources`, `SignalAsyncResources`, `FlushHiZStencil`, `SetShaderGPRAllocation`, `SetPredication`, `sub_82320200`, `GpuLoadShaderConstantF`, `Set*ShaderConstantF`, `Clear`/`ClearF`, `Resolve`, `Draw*`, plus dead-path trap hooks.
- **Exit criteria:**
  1. `ssx.exe --ssx_renderer=native` boots past intro logos to the title screen with audible menu music and responsive button navigation, showing the solid test color + ImGui FPS overlay at target guest refresh rate (`--video_mode_refresh_rate=240 --ssx_present_interval=2`).
  2. Zero `ERR[D3D]: The GPU is hung!`, zero unexpected `CP_RB_WPTR` writes after device creation, zero dead-path trap warnings, clean shutdown.
  3. `ssx.exe --ssx_renderer=xenos` runs identically to baseline `main`.
  4. Verify `sub_8233D770`/`sub_8233C870`/`sub_8233CA20` vblank handshake and extract `sub_8233F3C0`/`F520`/`F5D0` VS patch-table layout for M1.

### M1 — Scaleform & Menu UI Drawn Natively
- **Goal:** Render boot splash screens, Scaleform GFx UI, fonts, and 2D menu overlays natively at 1× (`1280×720`) on Windows Vulkan (and early smoke-test on macOS/MoltenVK).
- **Files / Classes to create:**
  - `src/native_renderer/shader_manager.h/.cpp` — XDK VS+VDecl microcode patcher, standalone `SpirvShaderTranslator`, disk SPIR-V cache.
  - `src/native_renderer/buffer_manager.h/.cpp` — 128 MiB native VB heap (`xe_shared_memory`), `DrawVerticesUP` ring, IB byte-swapper, static `QUADLIST` IB.
  - `src/native_renderer/texture_manager.h/.cpp` — lazy fetch-constant texture cache, `texture_load_*_cs.h` compute untiler, `PhysicalRangeWatcher` on `rex::memory::Memory`.
  - `src/native_renderer/state_decoder.h/.cpp` — reads `D3DDevice` shadow Xenos registers (`dev+10368..10863`, `dev+10112`, `dev+1152`) and builds `SystemConstants` + pipeline keys.
  - `src/native_renderer/pipeline_cache.h/.cpp` — `VkPipeline` + `VkRenderPass` + `SingleLayoutDescriptorSetPool` cache.
  - `src/native_renderer/render_target_manager.h/.cpp` — basic 1× `8_8_8_8` color RT + `D32F_S8` DS, `Clear`/`ClearF`, 2D `Resolve` (frontbuffer + UI targets), `Swap` gamma/copy compute pass.
- **Hooks added/activated:** `CreateVertexShader`, `CreatePixelShader`, `CreateVertexDeclaration`, `CreateRT`/`CreateDS`, `SetRenderTarget`, `SetDepthStencilSurface`, `VB_Lock`/`VB_Unlock`, `IB_Lock`/`IB_Unlock`, `D3DResource_Release`, real implementations of `Clear`/`ClearF`, `DrawVertices`, `DrawIndexedVertices`, `DrawVerticesUP`, `GpuLoadShaderConstantF`, `Set*ShaderConstantF`, and 2D `Resolve`.
- **Exit criteria:**
  1. Press-Start screen and main menu UI (text, icons, backgrounds, button prompts) render cleanly with zero Vulkan validation errors.
  2. Automated screenshot diff vs `rexgpu-xenos` on 2D UI checkpoints achieves **SSIM ≥ 0.98** with zero inverted R/B channels, wrong blending, or clipped glyphs.
  3. Smoke-test passes on macOS/MoltenVK (validating `image_view_format_swizzle = false` path early).

### M2 — 3D Scene in Menus (World Globe & Rider Preview)
- **Goal:** Full 3D rendering in the frontend menus (rider character, gear, lighting, shadows, depth-tested UI).
- **Additions:**
  - Complete `StateDecoder`: full depth/stencil ops, separate front/back stencil, polygon offset, culling/winding, user clip planes, alpha test, alpha-to-coverage, blend constants, `TRIANGLESTRIP` primitive restart.
  - `RenderTargetManager`: `2_10_10_10_FLOAT_EDRAM` (7e3 → `RGBA16F`), `16_16_FLOAT`, `24_8_FLOAT` / `24_8` depth targets, 4× MSAA RTs/DSs, EDRAM tile-range aliasing tracker.
  - `Resolve` extensions: depth (`24_8_FLOAT`) → `R32_SFLOAT` texture shader, 4× MSAA resolve shader, mip-chain resolve (`DestLevel 0..8`), `16_16_16_16_EXPAND` / `16` / `8_8` format conversions.
  - `TextureManager`: Cube, 2D Array, and 3D CPU-uploaded textures (LUTs, skyboxes).
- **Exit criteria:**
  1. 3D rider preview and Earth globe menus render with lighting, shadows, transparency, and depth sorting matching `rexgpu-xenos`.
  2. Automated screenshot comparison vs `rexgpu-xenos` across 3 deterministic menu checkpoints achieves **SSIM ≥ 0.96** (minor floating-point/filtering differences only) with zero Vulkan validation errors and zero unexamined EDRAM-aliasing warnings.

### M3 — Full Race (Post-FX, Shadow Cascades & Snow Trail Volume)
- **Goal:** Complete gameplay parity during downhill races.
- **Additions:**
  - Sub-rect `Resolve` (`pSourceRect`, `pDestPoint`) for the `1024×3072` 3-cascade shadow atlas and partial screen resolves.
  - **3D volume slice `Resolve`** (`128×128×256` `VK_IMAGE_TYPE_3D` snow-trail texture written slice-by-slice via `DestSliceOrFace` `r9`).
  - Verify full SCRAPE post-FX chain: `1120×584` 7e3 HDR → `560×292` 4×MSAA → `280×146` bloom mip pyramid (`0..8`) → `16×16` luminance adaptation → motion blur / displacement → `1280×720` final resolve.
  - **Scene resolution patch (`--ssx_scene_full_res`, default on):** `sub_82FB6120` is the guest scene-size table; its only caller `sub_82FB6968` hardcodes mode 4 (`1120×584`), which the final composite upscales into `1280×720`. The cvar remaps mode 4 to mode 1 (`1280×720`) in the guest, so both `--ssx_renderer=native` and xenos see the larger scene; the half-res post-FX surfaces follow (`560×292` → `640×360`, `280×146` → `320×180`). Races also create a full-res 1× post-FX depth at EDRAM base 1440: at `1280×720` it declares 720 tiles but only `2048−1440 = 608` fit, so the last 112 tiles would wrap onto the base-0 scene color. Its two full-screen draws per frame have depth writes off, but the game also clears color+depth+stencil in one full-surface `ClearF` while that depth is bound; the depth/stencil part of that clear is what wrote the wrapped 112-tile tail and produced a translucent band + ghosted HUD on xenos. The ClearF hook now keeps the full color clear and drops the depth/stencil part for this 1280×720 surface only (the `640×360` depth at the same base and the base-720 scene depth clear normally). `RenderTargetManager::ComputeEdramLayout` additionally clamps the *tracked* range to the addressable `[1440..2048)` (logged as `608t of 720t, clipped to EDRAM`) and never claims the wrapped tiles; the host depth image remains `1280×720`, so native rendering is unchanged. A one-shot INFO notes if a clipped surface is ever bound as a potential write attachment. The xenos plugin still wraps in its own EDRAM model, but the wrapped tiles are no longer written; an ON race was checked for visual corruption and matches native ON.
  - **Verified (M3 race probes):** `FlushHiZStencil` only emits a `TILE_FLUSH` event, not a
    cull mode. In race draw logs `RB_HIZCONTROL` is non-zero on 3131/3131 draws, but the
    HiStencil control bits (bit 2 / bit 3) are set on only 4 draws each, and every draw
    that sets either bit also has `RB_DEPTHCONTROL.stencil_enable=1`; the real stencil
    func/ref/mask/ops are translated into the Vulkan pipeline. `PA_SC_VIZ_QUERY` is 0 on
    every draw, and `SetPredication` is never invoked on the native path (the 1×/frame
    `r4=0` call is inside bypassed `sub_8233CA20`; the non-zero bin-mask callers never
    ran). No visual difference was found, so no renderer fix was needed.
- **Exit criteria (status: done).** Input playback cannot reproduce a race frame-for-frame
  (loading time, timing and random state diverge between runs), so the criteria were
  revised to:
  1. A full JT2 race played to the results screen and back to the menu on native with
     `--vulkan_validation_enabled=true`: 0 crashes, 0 hangs, only the known
     `VUID-vkQueueSubmit-pSignalSemaphores-00067` and `ShaderOutputNotConsumed` messages,
     0 failed draws or resolves, `invalid_fetch=0`, `dead_path_hits=0`. Met with a manually
     played race (6.3M draws, 321k resolves).
  2. Pre-race frames and race frames whose HUD race clock / distance match score
     **SSIM ≥ 0.95** on ≥5 captures (peak briefing 0.992, race_06s 0.978, race_16s 0.975,
     ride_06s 0.970, race_09s 0.969); snow-trail volume slices, shadow cascades and the
     bloom / luminance / post-FX chain were checked with resolve dumps; menu checkpoints
     score ≥ 0.97.
  - Known remaining difference: native output is globally ~1–3/255 brighter (deferred).

### M4 — Performance, Resolution Scaling, Pre-Warm & macOS Validation
- **Goal:** Production performance on macOS/MoltenVK and Windows Vulkan, 2×+ resolution scaling, and stutter-free races.
- **Additions:**
  - `--ssx_resolution_scale=N` (2× = `2240×1168` internal / `2560×1440` output, 3×, etc.) across `RenderTargetManager`, `Resolve`, `SpirvShaderTranslator`, and `SystemConstants::textures_resolution_scaled`.
  - Persistent shader/pipeline cache with startup pre-warm (implemented as record-and-replay, §5.4; a `.fxo` extractor reading `bootcache.big` + `cache1.big` would only add content the player has not reached yet, so it is not planned).
  - MoltenVK / Apple Silicon optimizations: audit render-pass `LOAD_OP_CLEAR`/`STORE_OP_DONT_CARE` on depth/MSAA attachments, descriptor-set reuse, upload buffer sizing, and `PhysicalRangeWatcher` page-fault counts on 16 KiB pages.
- **Implemented (Windows Vulkan, 1×, RTX 4070):** `--ssx_native_perf_stats` reports the
  guest-thread cost per second with a per-stage µs/draw breakdown. On the automated race
  (~1200 draws/frame) the draw hook went from ~7.9 to ~2.9 µs/draw and the guest frame
  rate from ~85-93 to ~114-119 fps; the remaining frame time is split evenly between the
  hooks and guest/driver work outside them. The wins were per-pass caching of pipeline,
  descriptor-set and dynamic state, descriptor-set reuse for identical texture bindings,
  copying only the vertex bytes a draw's index range references, linear index conversion,
  a fetch-constant texture resolve cache, and a sequence-counter shortcut for the EDRAM
  `NeedsSync` scan. The hook cost is below the ~8 µs/draw budget, so recording Vulkan
  commands on a worker thread is not required at 1× on this hardware.
- **GPU-bound diagnosis (`--ssx_native_gpu_timing`, default `false`):** per-submission-slot
  timestamp `VkQueryPool`s measure draw/clear render passes (with a
  size/format/MSAA/depth+draws label for ranking), resolves, EDRAM alias transfers,
  texture-load compute and the present composite, plus the whole command-buffer span so
  unbracketed time is visible. Timestamps are written outside render passes (before
  `vkCmdBeginRendering` / after `vkCmdEndRendering`, around compute / copy / blit), which is
  required for MoltenVK on Apple Silicon; results are read with `vkGetQueryPoolResults`
  without `WAIT` only after the slot's fence has completed. The once-per-second report is
  independent of `--ssx_native_perf_stats`; when the cvar is off no query pools exist.
- **macOS shader cost (`--ssx_native_spirv_relax`, default `1` on MoltenVK):** the real cause
  of the GPU-bound Mac races below. The SDK translator marks every ALU add/mul
  `NoContraction`; SPIRV-Cross (inside MoltenVK) turns each into a call to a
  `[[clang::optnone]]` `spvFAdd` / `spvFMul` helper (~27k calls across the race's shaders, ~450
  in one HDR pixel shader), which Apple's compiler cannot inline. Dropping the decoration
  (mask 1) took an M1 Pro race from ~27 fps (37.6 ms frame, 25.9 ms fence wait) to ~88 fps
  (11.5 ms frame, 0.9 ms fence wait), so Mac races are CPU-bound now. Also dropping
  `SignedZeroInfNanPreserve` (mask 2) or forcing `MVK_CONFIG_FAST_MATH_ENABLED=1` gains nothing
  more and corrupts some textures (purple), so only mask 1 is applied by default. The other
  drivers keep the exact translation (mask 0) since NVIDIA is not GPU-bound here.
- **macOS render-pass overhead (`--ssx_native_pass_merge`, default `true`):** an M1 Pro race
  ran at ~25-27 fps with a 33-39 ms GPU frame (`--ssx_native_gpu_timing`): render passes
  25-30 ms over 44-75 passes/frame, resolves 1.8-2.2 ms (46/f), EDRAM transfers 2.1-2.5 ms
  (3/f), unbracketed 3.4-5 ms, while the draw hooks cost only ~1.3 ms/frame of CPU. The same
  race on an RTX 4070 is ~3.6 ms (passes 1.9, resolves 1.4, transfers 0.2). Top Mac passes:
  `1280x720 k_8_8_8_8 +D24FS8` 14-15 ms over 8-17 passes (post-tonemap LDR 3D: foliage /
  particles; 0.8 ms on Windows), the main HDR `k_2_10_10_10_FLOAT +D24FS8` pass 5-6 ms
  (0.34), and nine 1-draw `128x128 k_8_8_8_8` passes at ~0.23 ms each, i.e. a large fixed
  cost per pass on the tile-based GPU. The pass-end breakdown (`--ssx_native_perf_stats`)
  shows that ~44 of the race's passes end at a resolve copy (shadow cascades, snow-trail 3D
  slices, luminance / bloom chains, post-FX ping-pong), which no Vulkan reordering can
  remove; the rest came from depth-only ClearF passes, depth-test-only draws with no writes,
  and draws needing a subset of the pass's attachments. Pass merge removes those (57.5 →
  50.5 passes/frame on Windows, clear-only passes 3 → 1, 12 attachments/frame begun with
  `LOAD_OP_CLEAR`); see AGENTS.md "Native renderer performance" for the rules. Still open:
  `STORE_OP_DONT_CARE` / `LOAD_OP_DONT_CARE` need proof that EDRAM aliases never read the
  contents (not done), and on MoltenVK timestamps can only be sampled at encoder boundaries,
  so compare fps with `--ssx_native_gpu_timing` off.
- **Exit criteria:**
  1. **Windows Vulkan:** Locked 120 fps at 1× and ≥100 fps (target 120 fps) at 2× QHD in races.
  2. **macOS Apple Silicon (MoltenVK):** ≥2× frame-rate improvement over `rexgpu-xenos` at 1× (target locked 60+ fps in races) and clean 2× scaling with zero visual regressions vs M3.
  3. Zero shader-compilation frame-time spikes (`max_frame_ms < 20 ms`) during a race after initial cache warm-up.

---

## 7. Risks & Open Questions

| # | Risk / Open Question | Impact | Early De-Risk Plan |
|---|---|---|---|
| **R1** | **XDK `D3DVertexShader` + `D3DVertexDeclaration` patch-table layout [Unverified]** — exact format read by `sub_8233F3C0`/`F520`/`F5D0` inside `sub_8233F710`. | Blocks M1 vertex shaders. | Disassemble/inspect lifted `sub_8233F3C0`/`F520`/`F5D0` at the end of M0; dump 10 unpatched vs patched VS blobs under `rexgpu-xenos` and unit-test our host patcher for byte-for-byte parity before M1 bring-up. |
| **R2** | **`Swap` (`0x8233D770`) ↔ `sub_8233C870` ↔ `SyncToPresentationInterval` (`0x8233D768`) pacing handshake [Unverified].** | Wrong signal deadlocks game or breaks `--ssx_present_interval`. | Inspect `sub_8233CA20` and `sub_8233C870` in M0; verify frame pacing at 60 fps and 120 fps (`--video_mode_refresh_rate=240 --ssx_present_interval=2`) as an M0 exit gate. |
| **R3** | **EDRAM cross-format aliasing without clear.** 23 of 30 surfaces specify explicit EDRAM tile bases. | Corrupted post-FX or shadows if a pass reads across mismatched formats/sizes. | Dump a single full race frame's `SetRenderTarget`/`Clear`/`Resolve` trace with EDRAM `[base, end)` ranges under `rexgpu-xenos` at start of M2; log any un-cleared overlap in native mode. |
| **R4** | **`D24FS8` float24 depth invariance & `Resolve` `Flags = 0x300` [Unverified].** | Distant mountain Z-fighting if `D32_SFLOAT` diverges from 20e4; subtle frontbuffer resolve behavior. | Check `0x300` bitmask in lifted `sub_823407C8` in M1; wire `kFloat24Truncating` behind `--ssx_native_float24_depth` to A/B test mountain vistas in M2/M3. |
| **R5** | **CPU-written static buffers & 16 KiB host page false faults on macOS ARM64.** | Frame drops if dynamic allocations share a 16 KiB page with a watched texture. | Never watch dynamic buffers (`VB_Lock`/`IB_Lock` track them directly) or GPU-resident resolve targets; expose a `page_faults/sec` counter in M1/M4 trace stats. |
| **R6** | **MoltenVK portability gaps** (`!imageViewFormatSwizzle`, `!shaderClipDistance`, `R16_UNORM` filtering, `maxStorageBufferRange`). | Broken colors or pipeline creation failures on macOS. | Rely on `SpirvShaderTranslator::Features(vulkan_device)` (already emits shader swizzles when `!imageViewFormatSwizzle`) and run an M1 macOS smoke test rather than waiting until M4. |
| **R7** | **Unobserved game modes** (photo mode, tutorials, replays, DLC) hitting 0-count APIs (`BeginTiling`, `CreateQuery`, `GpuBeginShaderConstantF`, `MRT`, `expBias != 0`). | Missing geometry or crashes in untested modes. | Keep loud one-shot `REXLOG_ERROR` traps (with caller LR) on all 0-hit paths in native mode; implement `GpuBeginShaderConstantF` scratch fallback and `expBias` scaling proactively. |
| **R8** | **`HiStencil` (`FlushHiZStencil` + states) and `SetPredication` (`0x823439F0`) [Verified M3].** | Visual divergence if HiStencil culling is used for a non-standard mask effect. | **Verified safe in race probes:** `FlushHiZStencil` is only a `TILE_FLUSH` event, not a cull mode. In race draw logs `RB_HIZCONTROL` is non-zero on 3131/3131 draws, but the HiStencil control bits (bit 2 / bit 3) are set on only 4 draws each, and every draw that sets either bit also has `RB_DEPTHCONTROL.stencil_enable=1`; the real stencil func/ref/mask/ops are translated to `VkPipelineDepthStencilStateCreateInfo` plus dynamic stencil state. `PA_SC_VIZ_QUERY` is 0 on every draw, and `SetPredication` is never called on the native path (the 1×/frame `r4=0` call is inside bypassed `sub_8233CA20`; non-zero bin-mask callers in `sub_823443B0`/`sub_82A7EA98` never ran; `distinct_SetPredication_r4=0`, `dead_path_hits=0`). No fix needed; if a future mode hits non-zero `r4`, run with `--ssx_native_predication_diag`. |

---

## 8. Verification Tooling

### 8.1 Automated Golden-Reference Screenshot Diff (`xenos` vs `native`)
- **Frame capture:** Both `rexgpu-xenos` and `NativeGraphicsSystem` present through `rex::ui::Presenter`, which already exposes `Presenter::CaptureGuestOutput(rex::ui::RawImage&)`. Add a lightweight diagnostic cvar `--ssx_capture_swaps=N1,N2,...` and `--ssx_capture_dir=<dir>` triggered from `Swap` (`src/overrides.cpp`) to write deterministic PNG frames at exact guest swap numbers.
- **Deterministic input playback:** Add a small `--ssx_input_script=<path>` replay hook (frame-indexed button/stick timeline feeding guest `XInputGetState`) to drive reproducible menu navigation and race runs across both renderers.
- **Diff script (`tools/diff_frames.py`):** Compares paired PNGs from `--ssx_renderer=xenos` and `--ssx_renderer=native`, reporting PSNR, SSIM, max per-channel delta, and generating side-by-side + 8× amplified error heatmaps for milestone sign-off.

### 8.2 Extended `--ssx_d3d_trace`
Keep `src/d3d_trace.cpp` operational in both `xenos` and `native` modes and add a `=== 6. NATIVE RENDERER STATS ===` section to `ssx_d3d_trace.txt`:
- Shader translations, PSO cache hits/misses, VS patch cache size.
- Texture cache: CPU uploads (bytes & count), GPU-resident resolve hits, `PhysicalRangeWatcher` invalidations/sec.
- VB heap utilization & `DrawVerticesUP` ring peak per frame.
- Safety counters: post-init `CP_RB_WPTR` writes, EDRAM un-cleared alias warnings, unhandled format/flag traps.

### 8.3 RenderDoc, Vulkan Validation & GPU Debug Labels
- **Vulkan Validation:** Run all milestone gates with `--vulkan_validation=true` (zero errors required to pass M1–M4).
- **RenderDoc / Metal GPU Capture:** Keep the existing `--renderdoc_capture_swap=N` (`-1` = F11) workflow. Emit `VK_EXT_debug_utils` labels (`vkCmdBeginDebugUtilsLabelEXT` / `vkCmdEndDebugUtilsLabelEXT`) around `Clear`, `Resolve -> <fmt> <w>x<h> [L<lv> S<sl>]`, `Draw #<n> (VS=<hash> PS=<hash>)`, and `Swap` so RenderDoc (Windows/Linux) and Xcode Metal GPU Capture (macOS) display clear guest-level pass hierarchies.
