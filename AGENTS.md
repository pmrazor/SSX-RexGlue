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
| `src/native_renderer/native_renderer_draw.cpp` | Native draw (`DrawIndexed`, `DrawAuto`, `DrawUP`), `ClearF`, and `Resolve` command recording via dynamic rendering; caches the recorded pipeline/descriptor-set/dynamic state per render pass and binds the ring index buffer once per submission |
| `src/native_renderer/perf_stats.h` | Guest-thread cost accounting for `--ssx_native_perf_stats` (`PerfStage`, `PassEnd` render-pass end reasons, `PerfLap`, `PerfScope`; all no-ops behind a cached bool when off) |
| `src/native_renderer/gpu_timer.{h,cpp}` | Per-submission-slot Vulkan timestamp query pools for `--ssx_native_gpu_timing` (`GpuTimer`, `GpuTimerScope`): regions are bracketed outside render passes, results are read without WAIT on completed slots, and the once-per-second report ranks render passes by label (color/depth size+format+MSAA, draws/pass) |
| `src/native_renderer/state_decoder.{h,cpp}` | `D3DDevice` big-endian shadow-register decoder into `RegisterFile`, host RT format mapping, and `SystemConstants` builder |
| `src/native_renderer/buffer_manager.{h,cpp}` | Vertex/index/constant upload (`BufferManager`): a persistent static vertex buffer cache and static converted-index-buffer cache (promoted after a buffer is reused on a later frame, invalidated through `PhysicalWriteWatcher`, demoted to the transient path when rewritten often), per-submission transient vertex rings (referenced index range only, de-duplicated) and per-submission UBO / dynamic index rings |
| `src/native_renderer/physical_write_watcher.h` | Shared guest physical-memory write watch (`PhysicalWriteWatcher`): one invalidation callback, 4 KiB page / 256 KiB block write epochs checked lock-free by the texture and buffer caches |
| `src/native_renderer/render_target_manager.{h,cpp}` | Host color and depth/stencil EDRAM render target image cache (`RenderTargetManager`; 2048-tile EDRAM range/ownership tracker, one-shot alias pair logging and shutdown summary, host-side color/depth 1x↔MSAA and same-layout format-reinterpretation ownership transfers via `--ssx_native_edram_transfers`, and `FindNewerColorAlias` for 1x→MSAA color resolve blits) |
| `src/native_renderer/alias_transfer_shaders.h` | Precompiled SPIR-V fullscreen vertex shader and 1x/MSAA color, depth, and stencil-bit fragment shaders for `RenderTargetManager` EDRAM ownership transfers |
| `src/native_renderer/pipeline_cache.{h,cpp}` | Descriptor set/pipeline layouts, SPIR-V `VkShaderModule` (de-duplicated by SPIR-V hash), `VkSampler`, and graphics `VkPipeline` cache (backed by a `VkPipelineCache`; `StablePipelineKey` run-independent pipeline identity, pre-warmed pipeline map adopted on the first draw-path miss, `GuestCreationStats` guest-thread translation/module/pipeline counters) |
| `src/native_renderer/shader_storage.{h,cpp}` | Persistent shader/pipeline cache and startup pre-warm (`ShaderStorage`, `--ssx_native_shader_cache`, `--ssx_native_shader_cache_dir`): records translated guest ucode + modification values and created pipelines in `shaders.bin`, saves the `VkPipelineCache` as `pipelines.vkc` (device/driver/UUID-checked), re-translates and re-creates them on worker threads from `InitializeShaderStorage` before the guest starts; atomic saves every 30 s when dirty and at shutdown |
| `src/native_renderer/vk_extra_functions.h` | Extra device-level Vulkan functions (`vkCmdCopyImage`, `vkCmdBlitImage`, `vkCmdResolveImage`, `vkCmdClearDepthStencilImage`, `vkCmdWriteTimestamp`, `vkGetQueryPoolResults`, pipeline-cache functions) |
| `src/native_renderer/texture_manager.{h,cpp}` | Native Vulkan texture manager (`TextureManager`: Xenos fetch decode, SDK `texture_load_*` compute untiling, image cache with physical-memory write-watch invalidation of CPU-written textures (`--ssx_native_texture_watch`, `--ssx_native_texture_stats`, `--ssx_native_texture_fetch_diag`), color and depth resolve copies (incl. EDRAM-alias 2:1 sample downsample blits) with failure breakdown, `--ssx_native_texture_dump` PNG readback test, `--ssx_native_resolve_dump` resolve readback) |
| `src/native_renderer/shader_manager.{h,cpp}` | Guest VS/PS/VDecl registry, host XDK vfetch/interpolator patcher, `SpirvShaderTranslator` SPIR-V cache, `--ssx_native_shader_test` & `--ssx_native_vs_patch_test` |
| `src/native_renderer/d3d_hooks.{h,cpp}` | Consolidated guest D3D9 hooks shared between `--ssx_renderer=native`, `--ssx_native_vs_patch_test`, and `--ssx_d3d_trace` |
| `src/d3d_trace.h`, `src/d3d_trace.cpp` | Optional runtime D3D9 call trace (`--ssx_d3d_trace`, writes `ssx_d3d_trace.txt`) |
| `src/fps_overlay.h`, `src/frame_stats.h` | ImGui FPS overlay and the guest frame stats it displays |
| `src/crash_handler.cpp` | Windows crash reporting to `ssx_crash.txt` |
| `src/auto_driver.{h,cpp}`, `src/png_writer.h` | In-process automation (`AutoRunner`, `--ssx_auto_*` cvars): synthetic gamepad input driver registered on the runtime's input system, script / auto-press runner, and guest-output PNG screenshots via `Presenter::CaptureGuestOutput` |
| `docs/native-renderer.md` | Design document for the native Vulkan D3D9 HLE renderer (architecture, hooks, resources, milestones) |
| `tools/` | `run_ssx_auto.ps1` (automated keyboard/scripted-input run with periodic and checkpoint screenshots), `tools/scripts/` (input scripts: `menu_tour.txt`, `m2_checkpoints.txt` menu checkpoints, `race_start.txt` menu-to-race checkpoints plus a hands-off ride), `compare_shots.ps1` (screenshot SSIM/diff comparison of two runs), `xexdump/` (XEX image dumper), `find_missing_funcs.py`, `build_datarefs.py`, `check_gotos.py`, scanner outputs (`missing*.txt`, `pruned.txt`) |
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
  (default `xenos`), `--ssx_resolution=720p|1080p|1440p|2160p` (default `720p`; `1080p` renders at 2x and downscales to 1920x1080),
  `--ssx_resolution_scale=1|2|3` (default `1`; overrides `--ssx_resolution` when explicitly set),
  `--ssx_render_fps` (default 60,
  0 = uncapped), `--ssx_present_interval` (guest vblanks per flip),
  `--video_mode_refresh_rate` (240 → 120 fps), `--resolution_scale=2`,
  `--render_target_path_d3d12=rov`, `--gpu_backend=vulkan|d3d12`, `--ssx_show_fps`,
  `--ssx_d3d_trace`, `--ssx_native_draws`, `--ssx_native_draw_log_frames`,
  `--ssx_native_draw_log_start_seconds`, `--ssx_native_draw_log_stride`,
  `--ssx_native_predication_diag`,
  `--ssx_native_edram_transfers`, `--ssx_native_resolve_dump`,
  `--ssx_native_shader_test`, `--ssx_native_texture_dump`, `--ssx_native_texture_watch`,
  `--ssx_native_texture_stats`, `--ssx_native_texture_fetch_diag`,
  `--ssx_native_vs_patch_test`, `--ssx_native_perf_stats`, `--ssx_native_gpu_timing`,
  `--ssx_native_pass_merge` (default `true`; fewer render passes, see "Native renderer
  performance"; `false` = the previous one-pass-per-attachment-set / pass-per-clear behaviour),
  Mac GPU-cost A/B diagnostics (default off, init-only): `--ssx_native_debug_tiny_viewport`
  (1x1 scissor, `native_renderer_draw.cpp`), `--ssx_native_debug_null_ps` (depth-only PS for all
  draws, `ShaderManager`), `--ssx_native_spirv_relax=MASK` (SPIR-V rewrite in
  `PipelineCache::CreateGuestShaderModule`: 1 NoContraction, 2 SignedZeroInfNanPreserve,
  4 DenormFlushToZero/RoundingModeRTE, 8 Invariant; default `-1` = 1 on MoltenVK (driverID),
  0 elsewhere: NoContraction became `[[clang::optnone]]` helper calls in MSL and cut M1 Pro
  races from ~88 to ~27 fps; mask 2 / fast math corrupts textures on macOS), `--ssx_native_spirv_dump=<dir>`
  (translated SPIR-V + ucode disassembly, `ShaderManager`),
  `--ssx_native_shader_cache` (default `true`; persistent shader/pipeline cache + pre-warm),
  `--ssx_native_shader_cache_dir` (default empty = `<cache_root>/native_vulkan`, i.e.
  `Documents/ssx/cache/native_vulkan` on Windows, `~/.local/share/ssx/cache/native_vulkan`
  elsewhere; the SDK's `--cache_root` moves it too),
  `--ssx_scene_full_res` (default `true`; guest-code patch remapping the 3D scene
  size from mode 4 = 1120x584 to mode 1 = 1280x720, applies to both renderers;
  races place a full-res post-FX depth at EDRAM base 1440, which declares 720
  tiles but only 608 fit, so `src/native_renderer/d3d_hooks.cpp` keeps only the
  color part of that depth's full-surface ClearF (its depth/stencil part would
  write the wrapped tail) and `RenderTargetManager` tracks only the addressable
  `[1440..2048)` range — the host depth image stays 1280x720, so rendering is
  unchanged; set `false` to restore the game's 1120x584 scene),
  `--ssx_native_anisotropic_override` (default 3 = 4x, mirrors the SDK's `anisotropic_override`,
  which only exists in the xenos plugin), `--ssx_auto_script`, `--ssx_auto_out_dir`,
  `--ssx_auto_seconds`, `--ssx_auto_menu_seconds`, `--ssx_auto_shot_every`.
- `tools/compare_shots.ps1 -Reference <xenos shots dir> -Test <native shots dir>` pairs
  `cp_<name>.png` checkpoints by exact file name first, then `shot_NNNNs.png` by timestamp
  (±`-MaxSkew` s), prints SSIM / mean abs diff / R-B-swap hint per pair (`Kind` =
  checkpoint/time), writes `report.csv`, diff and side-by-side PNGs to `<Test>\compare`;
  exit 1 if any SSIM < `-Threshold`.
- Crash reports go to `ssx_crash.txt` next to the exe. Symbolize offsets with
  `llvm-symbolizer --obj=<exe or dll> --relative-address 0x...`. On Windows the ssx
  Release build emits `ssx.pdb` (`-gline-tables-only -gcodeview` + `/DEBUG` on the `ssx`
  target only; guest code resolves to `sub_XXXXXXXX` via public symbols). The SDK install
  step does not copy PDBs, so `out/install/win-amd64/bin/rexruntime.pdb` can be stale: use
  the one next to the freshly built DLL in `../rexglue-sdk/out/win-amd64/Release/`.

### Automated runs

- `tools/run_ssx_auto.ps1` launches ssx, drives it with scan-code keys
  (`--mnk_mode=true`), takes client-area PNGs (`shot_NNNNs.png`), closes via WM_CLOSE
  (kill after 20 s), and reports the exit code and any new `ssx_crash.txt`.
  Defaults: `-Exe` = repo `out/build/win-amd64-release/ssx.exe`, `-GameRoot` = repo `game`,
  `-OutDir` = `%TEMP%\ssx_run\<timestamp>`. Use `-ExtraArgs` for extra flags.
- Auto-press mode (default): alternates START and A every ~1.5 s; `-MenuSeconds N`
  switches to A only after N seconds (START pauses a race).
- Scripted mode: `-Script <file>` executes a plain-text step list and disables the
  `-MenuSeconds` auto-presses; `-ScreenshotEvery` still takes periodic shots and
  `-Seconds` remains an overall cap. One step per line, blank lines and `#` comments
  are ignored (trailing comments too):
  - `wait <seconds>` - float.
  - `press <button> [count] [interval_s]` - `count` defaults to 1, `interval_s` to 0.5 s.
  - `hold <button> <seconds>` - key down for the duration, then up.
  - `shot <name>` - writes `<OutDir>\cp_<name>.png` (name: letters, digits, `_ - .`).
  - `end` - close the game; remaining steps are skipped.
  Every executed step is appended to `<OutDir>\script_log.txt` with a wall-clock
  timestamp and elapsed run time. Example: `tools/scripts/menu_tour.txt`.
- Buttons: `A B X Y START BACK LB RB LT RT LS RS` (stick presses), `UP DOWN LEFT RIGHT`
  (D-pad), `LUP LDOWN LLEFT LRIGHT` (left stick), `RUP RDOWN RLEFT RRIGHT` (right stick);
  aliases `L3`/`R3` and `DPAD_UP`/`DPAD_DOWN`/`DPAD_LEFT`/`DPAD_RIGHT`.
- `--mnk_mode` mapping (defaults from SDK `src/input/mnk/mnk_input_driver.cpp`;
  `keybind_*` cvars can override them, but the script sends the physical scan codes
  below, so keep the defaults). Modifier matching is exact: D-pad is `Shift+Arrow`,
  bare arrows are the right stick.

  | Gamepad | SDK default keys | Script sends |
  |---|---|---|
  | A | Semicolon, Space | Space (0x39) |
  | B | Quote, Backspace | Backspace (0x0E) |
  | X | L | L (0x26) |
  | Y | P | P (0x19) |
  | START | X, Return | Return (0x1C) |
  | BACK | Z, Tab | Tab (0x0F) |
  | LB / RB | 1 / 3 | 1 (0x02) / 3 (0x04) |
  | LT / RT | Q,I / E,O | Q (0x10) / E (0x12) |
  | LS / RS press | F / K | F (0x21) / K (0x25) |
  | D-pad up/down/left/right | Shift+Up/Down/Left/Right | Shift (0x2A) + arrow (0x48/0x50/0x4B/0x4D, extended) |
  | Left stick up/down/left/right | W/S/A/D | W (0x11) / S (0x1F) / A (0x1E) / D (0x20) |
  | Right stick up/down/left/right | Up/Down/Left/Right | arrows (extended) |
  | GUIDE | unbound | not scriptable |

  `mnk_mouse` is off by default, so the right stick is keyboard-only; mouse look is opt-in.
  Scan codes are positional, so the script's choices assume a US keyboard layout
  (Space/Return/Tab/Backspace are layout-stable; letters and digits are not).
- Example (auto): `powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Seconds 60 -ExtraArgs "--ssx_renderer=native"`
- Example (scripted checkpoints): `powershell -NoProfile -ExecutionPolicy Bypass -File tools\run_ssx_auto.ps1 -Script tools\scripts\menu_tour.txt -ScreenshotEvery 0 -ExtraArgs "--ssx_renderer=native"`
- The game window (class `SDL_app`) must be able to take foreground focus; keep the desktop idle while it runs.
- `-Headless` (automatic when the script's desktop is not the input desktop) switches to the
  in-process `AutoRunner`: the script passes `--ssx_auto_*` cvars, a synthetic gamepad replays the
  same script / auto-press modes, and shots come from the presenter's guest output (guest
  resolution, no FPS overlay), so do not compare headless shots with SendInput client-area
  shots (different size).
- `tools/scripts/race_start.txt` (~200 s, use `-Seconds 240 -ScreenshotEvery 0`) goes title ->
  World Tour -> Rockies -> Whitehorn -> JT2: RACE IT!, takes `peak_briefing`, `gate_ready`,
  `race_launch`, `race_03s`..`race_20s` (pre-race camera, static scene), then presses A once and
  rides hands-off with `ride_02s`..`ride_63s`. Loading time varies by a few seconds between runs,
  so SSIM of race checkpoints swings even xenos vs xenos; pick pairs whose race clock / distance
  in the HUD match before judging a renderer difference (the `race_16s`/`race_20s` and early
  `ride_*` shots usually line up).

### Native renderer performance

- Guest-thread draw cost is the frame-rate limit in races, so the native renderer keeps
  per-draw CPU work low and has an instrumentation switch:
  `--ssx_native_perf_stats` (default `false`) logs three lines once per second:
  1. `fps`, draws per frame (hook calls and completed), clears/resolves/submissions per
     frame, render passes, textures per draw, vertex/index/constant KiB per frame.
  2. Frame time vs time inside our hooks (draw hooks, clear, resolve, swap, fence waits)
     and µs per draw.
  2b. `passes/f empty ends/f: targets subset superset sync clear resolve texload rtcreate
     submit other | merge merged_draws/f no_effect_draws/f clears/f: in_pass deferred folded
     load_op_clear`: why each render pass ended (`PassEnd`; in races ~44 of ~50 passes end
     at a resolve copy, which cannot run inside a pass) and what `--ssx_native_pass_merge`
     saved.
  3. Per-stage µs per draw: `mutex`, `const_sync`, `decode`, `shader`, `rt`, `tex`,
     `samp`, `desc`, `vtx`, `idx`, `cpack`, `cupload`, `pipe`, `begin_rt`, `record`,
     `other` (draw-hook time not charged to a named stage). A fourth line reports vertex
     streams/frame (and how many copied only the referenced index range), the whole-buffer
     equivalent and VB/IB/texture lock notifications.
  4. `create translate=N (ms) modules=N (ms) pipelines=N (ms) prewarm_hits(...)
     worst_frame=ms frames>20ms=N`: guest-thread SPIR-V translations (incl. ucode analysis),
     `vkCreateShaderModule` and `vkCreateGraphicsPipelines` in that second, translations /
     pipelines taken from the pre-warm instead, and the worst swap-to-swap frame time.
- Independently of the cvar, every frame over 50 ms that did creation work logs a
  `NativeRenderer hitch:` line, and shutdown logs `NativeRenderer creation summary` (run
  totals, worst frame, frames > 20 ms). The pre-warm logs `ShaderStorage: pre-warm done ...`.
  Cold vs warm cache comparison: delete the cache directory, run, then run again.
- GPU-bound frames are diagnosed with `--ssx_native_gpu_timing` (default `false`), which
  works with or without `--ssx_native_perf_stats` and creates no query pools when off. Each
  of the four submission slots owns a generous timestamp `VkQueryPool`; the pool is reset at
  the start of the slot's command buffer and read with `vkGetQueryPoolResults` (no
  `WAIT`) once the slot's fence has completed. To support MoltenVK / Apple Silicon, which
  only allows timestamps at Metal encoder boundaries, every region is bracketed with two
  timestamps written **outside** render passes (before `vkCmdBeginRendering`, after
  `vkCmdEndRendering`, and around compute / copy / blit work). Regions are draw render
  passes (whole pass span; labeled with color size/format/MSAA, depth size/format and the
  draw count), clear-only passes, resolves (`texture_manager` copies/blits/downsample
  blits), EDRAM alias transfers (`render_target_manager` transfer draws and copy-image fast
  path), texture loads (`texture_manager` untile compute), and the present composite.
  Once per second it logs
  `NativeRenderer gpu: frame=X ms passes=X (N) resolves=X (N) transfers=X (N) texload=X (N) present=X other=X bracketed=X`
  where `frame` is the first-to-last timestamp span of the whole command buffer and `other`
  is the unbracketed remainder, plus a second line with the top 8 pass labels by GPU
  ms/frame (`n/f`, `draws/pass`). Averages are per collected submission, so the few frames
  still in other slots do not skew the window.
- Measurement recipe (automated run; the helicopter interior at ~55-90 s settles at
  ~150-170 draws/frame, the race after ~90 s at ~1000+):
  `tools\run_ssx_auto.ps1 -Seconds 150 -MenuSeconds 200 -ExtraArgs "--ssx_renderer=native --ssx_present_interval=1 --video_mode_refresh_rate=480 --ssx_native_perf_stats=true --log_file=<out>\run.log"`.
  Compare with `Guest FPS:` lines from a run with the cvar off (the instrumentation
  itself costs a few hundred ns per draw).
- Render passes (`--ssx_native_pass_merge`, default `true`; init-only): passes are the
  fixed GPU cost that matters on tile-based GPUs (Apple Silicon / MoltenVK: every pass loads
  and stores its attachments and is a Metal encoder boundary). With the cvar on:
  a draw that needs only some of the active pass's attachments (depth test off, or color
  writes masked) stays in it (`WidenToCurrentPassLocked`; pipeline formats follow the pass's
  attachments; never when the extra attachment needs an EDRAM sync or the render area would
  clip); ClearF / resolve clears inside a pass that has the targets are recorded in place,
  otherwise they are deferred (`PendingClear`) and folded into the next pass on the same
  targets (`LOAD_OP_CLEAR` when the clear covers the whole attachment, separate depth /
  stencil load ops, else `vkCmdClearAttachments`); anything else that ends the pass
  (`EndRenderingLocked`) first begins the clear's own pass, so command order is unchanged;
  a fold is refused when an EDRAM transfer could read a cleared target's tiles. Depth-test
  only draws with no color / depth / stencil writes and no `PA_SC_VIZ_QUERY` are skipped
  (`no_effect`), resolve sources stay in `TRANSFER_SRC` until the next pass, and resolve
  copy barriers use vertex/fragment/compute stages instead of `ALL_COMMANDS`. Store ops stay
  `STORE` and loads `LOAD` otherwise (EDRAM aliasing can read any target later). Race
  (RTX 4070): 57.5 → 50.5 passes/f, 3 → 1 clear-only passes/f, 12 `LOAD_OP_CLEAR`/f; GPU
  time unchanged on desktop (~3.7 ms).
- Costs reduced or removed in the draw path (measured with `--ssx_native_perf_stats`):
  the shadow register block is still decoded per draw, but that only costs ~0.1 µs, so it
  was left alone; the wins came from caching per-draw pipeline/descriptor/dynamic state
  (cached in `RecordedDrawState` until the render pass changes), deduplicating descriptor
  set allocation + `vkUpdateDescriptorSets` for identical texture bindings
  (`texture_set_cache_`, keyed by layout + views + samplers and cleared per submission),
  copying only the byte span of each vertex buffer that the draw's index range references
  (`AllocateTop` + `UploadGuestRange`, de-duplicated per submission) instead of whole
  buffers, branch-free index conversion (`CopyIndicesLinear`), a texture fetch decode fast
  path (`TextureManager` cache keyed on the 6-dword fetch constant), and a
  `write_seq_counter_` shortcut for the 2048-tile `NeedsSync` scan (`no_sync_seq`).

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
  - `sub_82FB6120`: 3D scene size table selected by `r4` (mode 1 = 1280x720,
    2 = 1280x646, 3 = 1200x720, 4 = 1120x584, 5 = 1120x576, 6 = 1040x585,
    7 = 1024x576, 8/default = caller fallback or 1280x720); `r7`/`r8` receive
    width/height. `sub_82FB6968` is its only caller and hardcodes mode 4.
  - `sub_82FB69D8`: derives the 1/width, 1/height shader constants from
    `this+40`/`this+44` (the fields `sub_82FB6120` fills).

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
