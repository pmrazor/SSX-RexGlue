# SSX (2012) — rexglue static recompilation

[![Play Video](https://img.youtube.com/vi/vwbwY8731oA/0.jpg)](https://www.youtube.com/watch?v=vwbwY8731oA)

A native Windows build of **SSX** (Xbox 360, 2012), made by
statically recompiling the game's PowerPC code to C++ with
[rexglue-sdk](https://github.com/rexglue/rexglue-sdk) v0.10.0. Graphics, audio
and the kernel still go through rexglue's runtime (derived from Xenia).

> This repository contains only the project setup, hand-written hooks, tools and SDK fixes. You need your own copy of the
> game; the recompiled C++ (`generated/`) is produced locally from your
> `default.xex` and must not be redistributed.

## Status

There are two renderer paths. The first is playable today; the second is in
development.

### 1. Playable today: Xenos GPU emulation (default, `--ssx_renderer=xenos`)

The game runs through rexglue's Xenia-derived GPU emulation (the "xenos" GPU
plugin, `rexgpu-xenos`) on a D3D12 or Vulkan backend.

| Platform | State |
|---|---|
| Windows (D3D12) | Boots, plays races, saves progress (tested on Windows 11, RTX 4070). 120 fps at 1x internal resolution (the game is locked to 30/60 fps on console). 2x (2560x1440, QHD) with the ROV render path: about 70-90 fps in races, 120 fps in menus. |
| Windows (Vulkan, `--gpu_backend=vulkan`) | Menus and races render correctly at 1x, about 95-115 fps in races on an RTX 4070. The 2x resolution fixes are D3D12-only, so use 1x. |
| macOS (Vulkan via MoltenVK) | Runs, but slow: the cost of emulating the Xenos GPU (EDRAM / render-target emulation) dominates. |
| Linux | Untested (rexglue supports it through Vulkan). |

Known issues: occasional UI texture glitches at 2x; online features (RiderNet)
are gone with EA's servers.

### 2. In progress: native renderer (`--ssx_renderer=native`, Vulkan)

Instead of emulating the Xenos GPU, the game's statically linked D3D9 calls are
hooked and rendered directly with Vulkan. The goal is much better performance
(especially on macOS) and clean higher resolutions. Design:
[`docs/native-renderer.md`](docs/native-renderer.md).

| Milestone | State |
|---|---|
| M0 infrastructure (mode switch, `NativeGraphicsSystem`, present path, fence timeline) | Done |
| M1 UI: intro videos, menus, Scaleform UI and text render natively at 120 fps on Windows | Done |
| M2 3D scenes in menus | Done |
| M3 races (post-processing, resolves, snow-trail volume) | Done (a full race runs natively; output is ~1-3/255 brighter than xenos) |
| M4 performance, resolution scaling and macOS validation | Next |

Native mode renders the whole game on Windows (races at ~110 fps uncapped at 1x on an
RTX 4070), but it is not validated on macOS yet and still renders at 1x only. It is for
development; the `xenos` path remains the default.

Why it is feasible: the game uses a clean, statically linked `d3d9` layer, and
runtime traces (`--ssx_d3d_trace`) showed no command buffers or memexport.
Shaders are translated with the SDK's `SpirvShaderTranslator` (extracted into a
static library by our SDK patch), and the vertex-fetch patching is
re-implemented on the host and verified byte-for-byte against the game.

## Requirements

- Windows 10/11 x64, a Direct3D 12 GPU
- Visual Studio 2022 (MSVC toolset + Windows SDK), LLVM/clang 20+, CMake 3.25+,
  Ninja, Python 3
- Your own SSX disc image, extracted so that `default.xex` and the `.big`
  archives are in `game/`

## Build

1. **rexglue-sdk with the SSX fixes.** Clone rexglue-sdk (full clone, not shallow),
   check out the v0.10.0 release commit and apply the patch. Upstream deleted the
   `v0.10.0` tag; commit `c94f5eb` ("Release v0.10.0") has the same tree:
   ```
   git clone https://github.com/rexglue/rexglue-sdk.git
   cd rexglue-sdk
   git checkout -B ssx-fixes c94f5eb
   git submodule update --init --recursive
   git am ../ssx/patches/rexglue-sdk-ssx-fixes.patch
   ```
   On Windows, git checks out
   libmspack's symlinks as text files; replace the stubs in
   `thirdparty/libmspack/cabextract/mspack` with copies of their targets. Then:
   ```
   cmake --preset win-amd64
   cmake --build out/build/win-amd64 --config Release --target install
   ```
2. **Recompile the game code.** From this directory, run the SDK's `rexglue`
   tool (in the SDK install's `bin/`) on the manifest. It reads
   `game/default.xex` and writes `generated/` (~4 minutes):
   ```
   rexglue codegen ssx_manifest.toml
   ```
3. **This project** (from an environment with `vcvars64.bat`, LLVM, CMake and
   Ninja on `PATH`):
   ```
   cmake --preset win-amd64-release
   cmake --build out/build/win-amd64-release
   ```
4. Copy the SDK's runtime DLLs (`rexruntime.dll`, `rexgpu-xenos.dll`,
   `TracyClient.dll`) next to `ssx.exe` if the build didn't. If the SDK was
   configured with `-DREXGLUE_ENABLE_FIDELITYFX=ON`, `amd_fidelityfx_dx12.dll`
   is required too.

### Linux / macOS

Same steps with the SDK's `linux-amd64`, `linux-arm64`, `mac-amd64` or
`mac-arm64` preset (Vulkan only; macOS needs Xcode 16+), then this project's
matching `*-release` preset. The project's Linux presets expect `clang-20`;
override `CMAKE_C_COMPILER`/`CMAKE_CXX_COMPILER` for other versions. The SDK
copies the Vulkan loader and MoltenVK next to the executable on macOS. Run with
`scripts/play_1x_120fps.sh`.

To try the Vulkan renderer on Windows, configure the SDK with
`-DREXGLUE_USE_VULKAN=ON` and run with `--gpu_backend=vulkan`.

## Run

Copy a launcher from `scripts/` next to `ssx.exe` and put (or link) the
extracted game folder next to it as `game`:

| Launcher | Internal resolution | Render path | Notes |
|---|---|---|---|
| `play_1x_120fps.bat` | 1280x720 | RTV | Stable 120 fps, lowest GPU load and input lag |
| `play_qhd.bat` | 2560x1440 | ROV | Sharper, ~70–90 fps in races |
| `play_1x_120fps.sh` | 1280x720 | Vulkan | Linux / macOS (macOS runs but is slow; Linux untested) |

An FPS counter is drawn in the top-left corner (`--ssx_show_fps=false` hides it).

## Options

| Option | Effect |
|---|---|
| `--ssx_renderer=xenos\|native` | Renderer backend: `xenos` (default GPU emulation plugin) or `native` (experimental Vulkan D3D9 HLE renderer, M1) |
| `--ssx_resolution=720p\|1080p\|1440p\|2160p` | In `--ssx_renderer=native` mode, output resolution preset (default `720p`): `720p` = 1x (1280x720), `1440p` = 2x (2560x1440), `2160p` = 3x (3840x2160), `1080p` = render at 2x (2560x1440) and downscale to 1920x1080 for presentation (supersampling); overridden when `--ssx_resolution_scale` is explicitly set |
| `--ssx_resolution_scale=1\|2\|3` | In `--ssx_renderer=native` mode, integer internal resolution scale (`1`, `2`, `3`; default `1`). When explicitly set, takes precedence over `--ssx_resolution` |
| `--ssx_scene_full_res` | Guest-code patch (both renderers): render the 3D scene at the full 1280x720 output size instead of the game's 1120x584 (remaps `sub_82FB6120` mode 4 to mode 1), so post-FX starts from the full resolution rather than an upscale; costs more EDRAM/GPU (default `true`; set `false` to keep the game's 1120x584 scene) |
| `--ssx_native_anisotropic_override=N` | In `--ssx_renderer=native` mode, forced anisotropic filtering for mipmapped bilinear/trilinear textures, matching the SDK's `anisotropic_override` used by the xenos renderer (`-1` = game setting, `0` = off, `1`..`5` = 1x..16x; default `3` = 4x like xenos) |
| `--ssx_native_draws=false` | In `--ssx_renderer=native` mode, skip recording guest draws and clears (M0 clear-only fallback) |
| `--ssx_native_shader_cache=false` | In `--ssx_renderer=native` mode, disable the persistent shader/pipeline cache (default `true`: records the shader translations and pipelines the game used, re-creates them on worker threads at the next start so first-use hitches disappear, and keeps a `VkPipelineCache` on disk) |
| `--ssx_native_shader_cache_dir=<dir>` | Directory of that cache (default empty = `<cache_root>/native_vulkan`, i.e. `Documents\ssx\cache\native_vulkan` on Windows and `~/.local/share/ssx/cache/native_vulkan` on Linux/macOS; the SDK's `--cache_root` moves it as well). Deleting the directory is always safe |
| `--ssx_render_fps=N` | Game render loop rate (game default 60, `0` = uncapped) |
| `--ssx_present_interval=N` | Guest vblanks per flip (game default 2) |
| `--video_mode_refresh_rate=N` | Guest refresh rate; frames ≤ rate / interval (240 → 120 fps) |
| `--resolution_scale=2` | 2x internal resolution |
| `--render_target_path_d3d12=rov` | ROV render path; at 2x, RTV spends most GPU time on EDRAM copies |
| `--ssx_show_fps=false` | Hide the FPS overlay |
| `--gpu_backend=vulkan` | Vulkan renderer when the SDK has both (SDK fix; default `any` = D3D12 first) |
| `--texture_partial_array_reload=false` | Disable partial reloads of array/3D textures (SDK fix, on by default) |

Diagnostics (off by default): `--ssx_d3d_trace` (traces guest D3D9 API calls,
histograms, shader blob counts, and dead-path checks, overwriting
`ssx_d3d_trace.txt` next to the exe every 10 s and at exit),
`--ssx_native_draw_log_frames=N` (with `--ssx_renderer=native`, logs every draw
with its bound textures' fetch constants, clear, resolve, and the raw
`RB_DEPTHCONTROL` / `RB_HIZCONTROL` / `PA_SC_VIZ_QUERY` plus stencil ref/mask for `N`
frames containing draws), `--ssx_native_draw_log_start_seconds=S` (starts that window
at the first frame `S` seconds after the first guest swap instead of the first frame),
`--ssx_native_draw_log_stride=K` (logs every `K`th frame of the window, so `N` logged
frames span `N*K` frames), `--ssx_native_predication_diag` (with
`--ssx_renderer=native`, logs `SetPredication` `r4` and its caller `LR` once per
distinct pair; the shutdown summary always prints the per-`r4` and per-`LR` call
counts),
`--ssx_native_resolve_dump=<dir>` (during the draw-log
window, reads back every resolve destination after its copy, logs per-channel float
min/max/mean and writes it as a PNG clamped to [0, 1] into `<dir>`; stalls the GPU after
each resolve),
`--ssx_native_shader_test` (with `--ssx_renderer=native`, translates each
distinct VS/PS microcode program via `SpirvShaderTranslator` and logs OK/failed
counts at shutdown and in `ssx_d3d_trace.txt`; malformed microcode is skipped, counted and
its container dumped as `ssx_shader_reject_*.bin` in the working directory, at most 16),
`--ssx_native_texture_dump=<dir>` (with `--ssx_renderer=native`, decodes and
uploads bound textures at each draw call, dumps mip 0 of the first 64 distinct
non-empty textures as RGBA8 PNGs into `<dir>`, and logs a per-format summary at
exit),
`--ssx_native_edram_transfers` (default `true`; with `--ssx_renderer=native`, copies overlapping
EDRAM tile ranges between aliased host color/depth render targets on first use),
`--ssx_native_texture_watch` (default `true`; with `--ssx_renderer=native`, detects
CPU writes into cached textures via physical-memory write watches; `false` rehashes
every cached texture's guest memory each frame, which is slow),
`--ssx_native_texture_stats` (with `--ssx_renderer=native`, logs texture validation
counters once per second),
`--ssx_native_texture_fetch_diag` (with `--ssx_renderer=native`, on a texture fetch
constant that cannot be decoded, logs one-shot diagnostics: the raw 6 dwords, decoded
type/dimension/format/size/base page/pitch/mips, the rejection reason, and the shader
stage, fetch/sampler slot and VS/PS hashes of the draw; up to 64 distinct constants,
plus per-reason counts at shutdown),
`--ssx_native_perf_stats` (with `--ssx_renderer=native`, logs once per second the frame
rate, draws per frame, guest-thread µs per draw inside the native draw hooks, µs per frame
spent in those hooks, and a per-stage breakdown — state decode, shader resolve, textures,
samplers, descriptors, vertex/index conversion, constant packing/upload, pipeline lookup,
EDRAM/render-target begin, Vulkan command recording, mutex wait, clears, resolves, swap and
fence waits, plus guest-thread shader translations / shader modules / pipeline creations
with their ms, pre-warm hits and the worst frame time of each second; off by default, every
accumulator is behind a cached bool so the measured build is unaffected when it is off),
`--ssx_native_gpu_timing` (with `--ssx_renderer=native`, logs once per second a per-category
GPU-time breakdown from Vulkan timestamp query pools: whole-submission span, draw/clear render
passes, resolves, EDRAM alias transfers, texture-load compute, present and unbracketed
`other`, plus the top 8 pass labels by GPU ms/frame with size/format/MSAA/depth format and
draws per pass; timestamps are written outside render passes, so it also works on MoltenVK /
Apple Silicon; off by default and creates no query pools when off),
`--ssx_native_pass_merge` (default `true`; with `--ssx_renderer=native`, reduces render passes:
keeps a draw or clear that needs only some of the active pass's attachments in that pass, defers
clears into the next pass on the same targets with `LOAD_OP_CLEAR`, skips depth-test-only draws
that write nothing, and leaves resolve sources in the transfer layout until the next pass; fewer
passes matter on tile-based GPUs such as Apple Silicon / MoltenVK; `false` restores one pass per
attachment-set change and a separate pass per clear),
macOS / MoltenVK GPU-cost A/B diagnostics (with `--ssx_renderer=native`; all off by default,
init-only, and the first three render wrong images on purpose):
`--ssx_native_debug_tiny_viewport` (1x1 scissor on every draw: pixel work vanishes, vertex
shading and binning remain), `--ssx_native_debug_null_ps` (every guest pixel shader is replaced
by the depth-only fragment shader: no color writes, no pixel textures, no alpha test),
`--ssx_native_spirv_relax=MASK` (not a diagnostic-only switch: default `-1` = `1` on MoltenVK,
`0` elsewhere; rewrites translated guest SPIR-V before
`vkCreateShaderModule`: `1` drops `NoContraction` decorations, which SPIRV-Cross / MoltenVK turn
into calls to `[[clang::optnone]]` `spvFAdd` / `spvFMul` helpers and made M1 Pro races
GPU-bound at ~27 fps (~88 fps with `1`), `2` drops the
`SignedZeroInfNanPreserve` execution mode so MoltenVK compiles with fast math (corrupts some
textures on macOS, as does `MVK_CONFIG_FAST_MATH_ENABLED=1`), `4` drops
`DenormFlushToZero` / `RoundingModeRTE`, `8` drops `Invariant`; may change rounding / NaN
results), `--ssx_native_spirv_dump=<dir>` (writes every translation the renderer uses as
`<vs|ps>_<ucode hash>_<modification>.spv` plus `<vs|ps>_<ucode hash>.ucode.txt`; convert with
`spirv-cross --msl`),
`--ssx_native_vs_patch_test` (with `--ssx_renderer=xenos`, verifies byte-for-byte
parity between the host vertex-fetch/interpolator patcher and guest `d3d9.lib` across
all draws, reporting match/mismatch counts at shutdown and in `ssx_d3d_trace.txt`),
`--ssx_auto_script=<file>`, `--ssx_auto_out_dir=<dir>`, `--ssx_auto_seconds=N`,
`--ssx_auto_menu_seconds=N`, `--ssx_auto_shot_every=N` (in-process automation used by
`tools/run_ssx_auto.ps1 -Headless` and on non-interactive desktops: a synthetic gamepad runs the
same script / auto-press modes and screenshots are read back from the presenter's guest output,
so they are guest-resolution PNGs without the FPS overlay),
`--d3d12_gpu_profile` (GPU time per category),
`--d3d12_log_texture_loads`, `--d3d12_diagnose_invalid_command_lists`,
`--log_wait_stats`, `--log_resolves`, `--dump_shaders=<dir>` (also SPIR-V on
Vulkan). With RenderDoc's Vulkan layer enabled, `--renderdoc_capture_swap=N`
captures the guest frame after swap N (`-1`: after pressing F11). Fatal errors write `ssx_crash.txt` next
to the exe.

## What's in here

| Path | Contents |
|---|---|
| `ssx_manifest.toml` | rexglue project manifest |
| `ssx_functions.toml` | Hand-fixed function boundaries |
| `ssx_datarefs.toml` | Function entry points found from data and `lis`/`addi` references |
| `src/main.cpp`, `src/ssx_app.h` | Entry point and `SsxApp` (wires the native graphics system, FPS overlay) |
| `src/overrides.cpp` | Guest hooks: `mfvscr` stub, frame-rate unlock (render loop interval, present interval), FPS counter, `ssx_*` cvars |
| `src/native_renderer/` | Experimental Vulkan D3D9 HLE renderer (`--ssx_renderer=native`): graphics system, draw path, state decoder, buffer/render-target/texture/shader managers, pipeline cache and consolidated D3D9 hooks |
| `src/d3d_trace.{h,cpp}` | Optional runtime D3D9 call trace (`--ssx_d3d_trace`, writes `ssx_d3d_trace.txt`) |
| `src/fps_overlay.h`, `src/frame_stats.h` | ImGui FPS overlay and the guest frame stats it shows (external overlays can't hook the runtime's swap chain) |
| `src/crash_handler.cpp` | Crash reporting to `ssx_crash.txt` |
| `src/auto_driver.{h,cpp}`, `src/png_writer.h` | In-process automation (`--ssx_auto_*`): synthetic gamepad input driver, script runner and guest-output PNG screenshots |
| `tools/` | XEX image dumper, the scripts that build `ssx_datarefs.toml`, `run_ssx_auto.ps1` (automated keyboard/scripted-input run with periodic and checkpoint screenshots, Windows; example scripts in `tools/scripts/`, e.g. `race_start.txt` for menu-to-race checkpoints) and `compare_shots.ps1` (SSIM screenshot comparison of xenos vs native runs) |
| `docs/native-renderer.md` | Design document for the native renderer |
| `AGENTS.md` | Onboarding guide for coding agents (layout, build, conventions) |
| `patches/` | rexglue-sdk fixes (see below) |
| `scripts/` | Launchers |

### rexglue-sdk fixes (`patches/`)

- Input: crash from concurrent device-list rebuilds (missing lock)
- Config/achievement files under non-ASCII (e.g. Korean) user folders
- Resolution scaling: small-mip copies and 3D-as-2D wrapper sizing (device
  removal with `INVALID_CALL`); volume resolves used the wrong height
  (`RB_COPY_SURFACE_SLICE`, ported from xenia-canary)
- Render target 8_8_8_8 ↔ 8_8_8_8_GAMMA transfer converted in the wrong direction
  (D3D12 and Vulkan)
- `--gpu_backend` to pick D3D12 or Vulkan when both are compiled in
- Vulkan: texture fetches read the result exponent bias from the wrong fetch
  constant word (SSX textures came out at 1/256 brightness); depth → stencil
  bit transfers (GPUs without `VK_EXT_shader_stencil_export`, e.g. NVIDIA) set
  every stencil bit; `VK_KHR_portability_enumeration` is requested only on
  macOS (RenderDoc rejects it)
- Vulkan performance: partial reloads of the snow trail volume (as on D3D12),
  and no per-bit stencil transfer draws from depth targets whose stencil can
  only be zero (`--vulkan_skip_zero_stencil_transfers`)
- Partial reloads of GPU-written slices of 2D array and tiled 3D textures (SSX's
  snow trail volume was fully reloaded many times per frame)
- Shader translation built as a standalone `rexshader` static library
  (`rex::shader`): Xenos shader/ucode/draw translation (`SpirvShaderTranslator`)
  and Vulkan SPIR-V / texture format helpers, linked by the native renderer
- Optional diagnostics listed above

### Regenerating `ssx_datarefs.toml`

```
tools/xexdump/build/xexdump.exe game default.xex tools/default_image.bin
python tools/find_missing_funcs.py tools/default_image.bin generated/default/ssx_register.cpp > tools/missing2.txt
python tools/build_datarefs.py tools/missing.txt tools/missing2.txt [--exclude codegen_output.txt]
python tools/check_gotos.py   # dangling labels left by mid-function candidates
```

## 한국어

SSX(2012, Xbox 360)를 rexglue-sdk로 정적 리컴파일한 Windows 네이티브 빌드입니다.
**게임 파일과 리컴파일된 코드는 포함되어 있지 않습니다.** 직접 소유한 게임에서
`default.xex`와 데이터 파일을 추출해 `game/` 폴더에 넣고 빌드해야 합니다.

**현황 (렌더러 두 가지 경로)**

1. **지금 플레이 가능 (호환 경로, 기본값):** rexglue의 Xenia 기반 GPU 에뮬레이션
   ("xenos" GPU 플러그인, D3D12 또는 Vulkan)으로 실행합니다. Windows에서 부팅, 레이스
   플레이, 저장이 되며 1x에서 120fps, 2x(QHD, ROV)에서 레이스 약 70~90fps입니다.
   macOS(MoltenVK)에서도 실행되지만 Xenos GPU 에뮬레이션(EDRAM/렌더 타깃) 비용 때문에
   느립니다. 알려진 문제: 2x에서 간헐적인 UI 텍스처 깨짐, RiderNet(온라인) 사용 불가.
2. **개발 중: 네이티브 렌더러 (`--ssx_renderer=native`, Vulkan):** Xenos GPU를
   에뮬레이션하는 대신 게임에 정적 링크된 D3D9 호출을 후킹해 Vulkan으로 직접
   렌더링합니다. 특히 macOS 성능과 고해상도 개선이 목표입니다. 설계는
   `docs/native-renderer.md`를 참고하세요. M0(기반)과 M1(UI: 인트로 영상, 메뉴,
   Scaleform UI, 텍스트를 Windows에서 120fps로 네이티브 렌더링)은 완료,
   M2(메뉴의 3D 장면)와 M3(레이스)도 완료했습니다. 다음은 M4(성능/해상도
   스케일링/macOS 검증)입니다. **네이티브 모드는 아직 1x 해상도만 지원하고
   macOS에서 검증되지 않았으므로 개발용입니다.** 기본값은 xenos 경로입니다.

- `play_1x_120fps.bat`: 기본 해상도, 120fps 안정
- `play_qhd.bat`: 2배 해상도(QHD), 레이스 약 70~90fps
- `play_1x_120fps.sh`: Linux/macOS용 (Vulkan)

## License

BSD 3-Clause for this repository's own files (see `LICENSE`). The patch in
`patches/` modifies rexglue-sdk, which is also BSD 3-Clause.

## Credits

- [rexglue-sdk](https://github.com/rexglue/rexglue-sdk) (BSD 3-Clause)
- [Xenia](https://github.com/xenia-project/xenia) / xenia-canary, which rexglue's
  runtime is based on
- SSX is © Electronic Arts. This project is not affiliated with or endorsed by EA.
