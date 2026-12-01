# AGENTS.md — onboarding guide for coding agents

> Keep this file updated when files, commands or conventions change.

## Project

- SSX (2012, Xbox 360, Title ID 4541096D) statically recompiled to C++ with
  [rexglue-sdk](https://github.com/rexglue/rexglue-sdk) v0.10.0.
- Graphics, audio and kernel go through rexglue's Xenia-derived runtime.
- GPU emulation is the "xenos" GPU plugin (`rexgpu-xenos.dll`); its ABI is in
  `../rexglue-sdk/include/rex/system/gpu_plugin.h`.
- The user supplies their own game files; nothing copyrighted lives in the repo.

## Layout

| Path | What it is |
|---|---|
| `ssx_manifest.toml` | rexglue project manifest (entry `game/default.xex`, output `generated/default`, includes the two tomls below) |
| `ssx_functions.toml` | Hand-fixed function boundaries (`0xADDR = { end = 0x... }`) |
| `ssx_datarefs.toml` | Function entry points found from data / `lis`+`addi` references (script-generated) |
| `generated/` | Codegen output. Gitignored. Never commit or redistribute. Functions are named `sub_XXXXXXXX` after guest addresses |
| `src/main.cpp` | Entry point (`REX_DEFINE_APP`) |
| `src/ssx_app.h` | `SsxApp` (`rex::ReXApp` subclass); wires `NativeGraphicsSystem` in native mode and creates/destroys the FPS overlay |
| `src/overrides.cpp` | Guest hooks and the `ssx_*` cvars |
| `src/native_renderer/native_graphics_system.{h,cpp}` | `IGraphicsSystem` implementation for `--ssx_renderer=native` (VulkanPresenter, GPU MMIO `0x7FC80000`, VBlank thread, no Xenos CP) |
| `src/native_renderer/native_renderer.{h,cpp}` | Native Vulkan D3D9 HLE renderer (lifecycle, host fence timeline, async resource sync, float constant banks, present compute pipeline) |
| `src/native_renderer/native_renderer_draw.cpp` | Native draw (`DrawIndexed`, `DrawAuto`, `DrawUP`), `ClearF`, and `Resolve` command recording via dynamic rendering |
| `src/native_renderer/state_decoder.{h,cpp}` | `D3DDevice` big-endian shadow-register decoder into `RegisterFile`, host RT format mapping, and `SystemConstants` builder |
| `src/native_renderer/buffer_manager.{h,cpp}` | Per-submission ring buffer (`BufferManager`) for vertex streams, converted/expanded index buffers, and constant UBOs |
| `src/native_renderer/render_target_manager.{h,cpp}` | Host color and depth/stencil EDRAM render target image cache (`RenderTargetManager`; per-target write order and `FindNewerColorAlias` for resolving an MSAA color surface last written through a 1x surface at the same EDRAM base) |
| `src/native_renderer/pipeline_cache.{h,cpp}` | Descriptor set/pipeline layouts, SPIR-V `VkShaderModule`, `VkSampler`, and graphics `VkPipeline` cache |
| `src/native_renderer/vk_extra_functions.h` | Extra device-level Vulkan functions (`vkCmdCopyImage`, `vkCmdBlitImage`, `vkCmdResolveImage`, `vkCmdClearDepthStencilImage`) |
| `src/native_renderer/texture_manager.{h,cpp}` | Native Vulkan texture manager (`TextureManager`: Xenos fetch decode, SDK `texture_load_*` compute untiling, image cache with physical-memory write-watch invalidation of CPU-written textures (`--ssx_native_texture_watch`, `--ssx_native_texture_stats`), color and depth resolve copies (incl. EDRAM-alias 2:1 sample downsample blits) with failure breakdown, `--ssx_native_texture_dump` PNG readback test, `--ssx_native_resolve_dump` resolve readback) |
| `src/native_renderer/shader_manager.{h,cpp}` | Guest VS/PS/VDecl registry, host XDK vfetch/interpolator patcher, `SpirvShaderTranslator` SPIR-V cache, `--ssx_native_shader_test` & `--ssx_native_vs_patch_test` |
| `src/native_renderer/d3d_hooks.{h,cpp}` | Consolidated guest D3D9 hooks shared between `--ssx_renderer=native`, `--ssx_native_vs_patch_test`, and `--ssx_d3d_trace` |
| `src/d3d_trace.h`, `src/d3d_trace.cpp` | Optional runtime D3D9 call trace (`--ssx_d3d_trace`, writes `ssx_d3d_trace.txt`) |
| `src/fps_overlay.h`, `src/frame_stats.h` | ImGui FPS overlay and the guest frame stats it displays |
| `src/crash_handler.cpp` | Windows crash reporting to `ssx_crash.txt` |
| `docs/native-renderer.md` | Design document for the native Vulkan D3D9 HLE renderer (architecture, hooks, resources, milestones) |
| `tools/` | `run_ssx_auto.ps1` (automated keyboard-driven run with screenshots), `compare_shots.ps1` (screenshot SSIM/diff comparison of two runs), `xexdump/` (XEX image dumper), `find_missing_funcs.py`, `build_datarefs.py`, `check_gotos.py`, scanner outputs (`missing*.txt`, `pruned.txt`) |
| `patches/rexglue-sdk-ssx-fixes.patch` | SDK fixes, git-format-patch series (14 commits), apply with `git am` |
| `scripts/` | Launchers: `play_1x_120fps.bat/.sh`, `play_qhd.bat` |
| `game/` | Extracted game files (copyrighted, gitignored) |
| `CMakeLists.txt`, `CMakePresets.json` | Build; links `rex::shader` and SDK boilerplate from `generated/rexglue.cmake` |

## Build

The SDK lives in the sibling directory `../rexglue-sdk`. On Windows, work in a shell
set up by `../rexenv.bat` (vcvars64 + LLVM + CMake + Ninja).

1. SDK: full clone, `git checkout -B ssx-fixes c94f5eb` (the v0.10.0 release commit; upstream
   deleted the `v0.10.0` tag), `git submodule update --init --recursive`, apply
   `patches/rexglue-sdk-ssx-fixes.patch` (`git am`),
   then `cmake --preset win-amd64` and
   `cmake --build out/build/win-amd64 --config Release --target install`.
   Vulkan too: configure with `-DREXGLUE_USE_VULKAN=ON`.
2. Codegen (about 4 min; needs `game/default.xex`): `rexglue codegen ssx_manifest.toml`
   (`rexglue` is in the SDK install's `bin/`). Re-run after any change to the tomls.
3. Project: `cmake --preset win-amd64-release`, then
   `cmake --build out/build/win-amd64-release`.
4. If the build didn't, copy `rexruntime.dll`, `rexgpu-xenos.dll`, `TracyClient.dll`
   next to `ssx.exe` (plus `amd_fidelityfx_dx12.dll` if the SDK enabled FidelityFX).

Non-Windows: use the matching `linux-*` / `mac-*` presets (Linux presets expect
`clang-20`). In `CMakeLists.txt`, `generated/default/ssx_register.cpp` (one function,
~110k registration calls) is compiled `-O0` with no precompiled header, and
`-fno-global-isel` is added on ARM64, because optimizing it stalls clang.

## Run

```
out/build/win-amd64-release/ssx.exe --game_data_root=<path to game> --gpu_plugin=xenos
```

- Launchers in `scripts/` expect the game folder next to the exe as `game`.
- Main cvars (full table in README "Options"): `--ssx_renderer=xenos|native`
  (default `xenos`), `--ssx_render_fps` (default 60,
  0 = uncapped), `--ssx_present_interval` (guest vblanks per flip),
  `--video_mode_refresh_rate` (240 → 120 fps), `--resolution_scale=2`,
  `--render_target_path_d3d12=rov`, `--gpu_backend=vulkan|d3d12`, `--ssx_show_fps`,
  `--ssx_d3d_trace`, `--ssx_native_draws`, `--ssx_native_draw_log_frames`,
  `--ssx_native_draw_log_start_seconds`, `--ssx_native_draw_log_stride`,
  `--ssx_native_resolve_dump`,
  `--ssx_native_shader_test`, `--ssx_native_texture_dump`, `--ssx_native_texture_watch`,
  `--ssx_native_texture_stats`, `--ssx_native_vs_patch_test`.
- `tools/compare_shots.ps1 -Reference <xenos shots dir> -Test <native shots dir>` pairs
  `shot_NNNNs.png` by timestamp (±`-MaxSkew` s), prints SSIM / mean abs diff / R-B-swap hint per
  pair, writes `report.csv`, diff and side-by-side PNGs to `<Test>\compare`; exit 1 if any SSIM < `-Threshold`.
- Crash reports go to `ssx_crash.txt` next to the exe. Symbolize offsets with
  `llvm-symbolizer --obj=<exe or dll> --relative-address 0x...`. On Windows the ssx
  Release build emits `ssx.pdb` (`-gline-tables-only -gcodeview` + `/DEBUG` on the `ssx`
  target only; guest code resolves to `sub_XXXXXXXX` via public symbols). The SDK install
  step does not copy PDBs, so `out/install/win-amd64/bin/rexruntime.pdb` can be stale: use
  the one next to the freshly built DLL in `../rexglue-sdk/out/win-amd64/Release/`.

### Automated runs

- `tools/run_ssx_auto.ps1` launches ssx, presses START/A with scan-code keys
  (`--mnk_mode`), takes client-area PNGs (`shot_NNNNs.png`), closes via WM_CLOSE
  (kill after 20 s), and reports the exit code and any new `ssx_crash.txt`.
  Defaults: `-Exe` = repo `out/build/win-amd64-release/ssx.exe`, `-GameRoot` = repo `game`,
  `-OutDir` = `%TEMP%\ssx_run\<timestamp>`. Use `-ExtraArgs` for extra flags.
- Example: `powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Seconds 60 -ExtraArgs "--ssx_renderer=native"`
- The game window (class `SDL_app`) must be able to take foreground focus; keep the desktop idle while it runs.

## Conventions

- Guest hooks live in `src/overrides.cpp`: `REX_HOOK_RAW(sub_X)` replaces a guest
  function; `REX_EXTERN(__imp__sub_X)` declares the original so the hook can call it.
- Cvars: `REXCVAR_DEFINE_*` (`REXCVAR_GET` to read). Document every new cvar in
  README's Options table.
- Known guest functions:
  - `sub_8233D770`: present wrapper (sole `VdSwap` caller).
  - `sub_8233C870`: D3D swap scheduler; flags bits 8-11 = vblank interval.
  - `sub_83047120`: fixed-rate thread loop; `sub_83046C48` is its interval check
    (used to cap the render loop).
  - `sub_83046110`: `mfvscr` stub.

## SDK changes

- Fixes are made as commits in `../rexglue-sdk` on top of v0.10.0 (commit `c94f5eb`), then
  exported into `patches/rexglue-sdk-ssx-fixes.patch` (format-patch style, applied
  with `git am`). Keep README's "rexglue-sdk fixes" list in sync.

## Missing functions at runtime

"Call to invalid or unregistered function" means codegen missed functions reached only
via data pointers or tail calls. Do not add addresses one by one; rerun the pipeline
from README ("Regenerating `ssx_datarefs.toml`"):

1. `tools/xexdump/build/xexdump.exe game default.xex tools/default_image.bin`
2. `python tools/find_missing_funcs.py tools/default_image.bin generated/default/ssx_register.cpp > tools/missing2.txt`
3. `python tools/build_datarefs.py tools/missing.txt tools/missing2.txt [--exclude codegen_output.txt]`
4. `python tools/check_gotos.py` (dangling labels from mid-function candidates)

Hand-fixed boundaries go to `ssx_functions.toml`. Re-run codegen afterwards.

## Pitfalls

- `--vsync=false` causes random crashes; avoid.
- After changing compiler versions, delete stale `cmake_pch*.pch` files.
- On Windows, git checks out libmspack symlinks as text stubs: replace the files in
  the SDK's `thirdparty/libmspack/cabextract/mspack` with real copies.
- The D3D12 debug layer may be unavailable; use `--d3d12_diagnose_invalid_command_lists=true`
  to bisect command list `Close()` failures.
- Vulkan GPU debugging: enable RenderDoc's layer and pass `--renderdoc_capture_swap=N`
  (`-1` = capture after F11).
- 2x resolution fixes are D3D12-only; use 1x on Vulkan.
- Guest shader containers (`pFunction`): `+4` ucode offset, `+8` ucode size, `+0x18`
  header offset of a program descriptor (`desc+0` program offset inside the ucode blob,
  `desc+4` program size). Most blobs start with literal float constants, so the Xenos
  program does not begin at the ucode offset. `Shader::AnalyzeUcode` trusts the control
  flow program (no bounds checks, null names for unknown fetch opcodes), so validate
  microcode before handing it to the SDK.
- Junctions from a worktree's `generated/` to the main workspace: building there can re-run
  codegen, which rewrites `generated/default/codegen.d` with the worktree's paths.

## Git / public repo rules

- `main` is the public branch. The repo is public.
- Never commit game data, `*.iso`, `generated/`, `out/`, `tools/default_image.bin`
  or logs (see `.gitignore`).
- Keep public files free of local absolute paths and personal info (names, emails).
  Use relative paths such as `../rexglue-sdk`.

## Current direction

- Windows D3D12 and Vulkan work (D3D12 holds 120 fps at 1x).
- macOS (Vulkan via MoltenVK) runs, but performance is limited by Xenos emulation.
- A native Vulkan D3D9 HLE renderer (hooking guest D3D calls instead of emulating
  the GPU) is designed in `docs/native-renderer.md`; milestone M1c (`--ssx_renderer=native`:
  `NativeGraphicsSystem`, `NativeRenderer` draw/clear/color-resolve dynamic rendering, host
  fence timeline, VBlank pacing, and `VulkanPresenter` output with no `rexgpu-xenos` loaded)
  is implemented.
