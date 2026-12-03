// ssx - Native Vulkan D3D9 HLE renderer: lifecycle, submissions, present and fences.
// The draw / clear / resolve path lives in native_renderer_draw.cpp.

#include "native_renderer/native_renderer.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ui/vulkan/util.h>

#include "native_renderer/gpu_timer.h"
#include "native_renderer/native_graphics_system.h"
#include "native_renderer/shader_manager.h"
#include "native_renderer/shader_storage.h"
#include "native_renderer/vk_extra_functions.h"

REXCVAR_DEFINE_INT32(ssx_native_draw_log_frames, 0, "SSX",
                     "Native renderer: log every draw / clear / resolve for the first N frames "
                     "that contain draws (0 = off).");
REXCVAR_DEFINE_INT32(ssx_native_draw_log_start_seconds, 0, "SSX",
                     "Native renderer: start the --ssx_native_draw_log_frames window at the first "
                     "frame N seconds after the first guest swap (0 = from the first frame).");
REXCVAR_DEFINE_INT32(ssx_native_draw_log_stride, 1, "SSX",
                     "Native renderer: log every Nth frame of the draw-log window (the window "
                     "covers ssx_native_draw_log_frames logged frames).");
REXCVAR_DEFINE_BOOL(ssx_native_predication_diag, false, "SSX",
                    "Native renderer: log SetPredication r4 and caller LR once per distinct "
                    "(r4, LR) pair (R8), and always include per-value counts in the shutdown "
                    "summary.");
REXCVAR_DEFINE_STRING(ssx_native_resolve_dump, "", "SSX",
                      "Native renderer debug: directory to dump every resolve destination as PNG "
                      "(plus float min/max/mean in the log) during the draw-log window. Stalls "
                      "the GPU after each resolve.");
REXCVAR_DEFINE_BOOL(ssx_native_draws, true, "SSX",
                    "Native renderer: record guest draws (false = M0 behaviour, only the clear "
                    "color is presented).");
REXCVAR_DEFINE_INT32(ssx_native_anisotropic_override, 3, "SSX",
                     "Native renderer: forced anisotropic filtering for eligible mipmapped "
                     "bilinear/trilinear textures, matching the SDK's anisotropic_override for "
                     "the xenos renderer (-1 = game setting, 0 = off, 1..5 = 1x/2x/4x/8x/16x; "
                     "default 3 = 4x like xenos).");
REXCVAR_DEFINE_BOOL(ssx_native_perf_stats, false, "SSX",
                    "Native renderer: log guest-thread cost per second (frames, draws, us per "
                    "draw inside the draw hooks with a per-stage breakdown, clears, resolves, "
                    "swap and fence waits).");
REXCVAR_DEFINE_BOOL(ssx_native_pass_merge, true, "SSX",
                    "Native renderer: reduce render passes (keep the pass when a draw or clear "
                    "needs only some of its attachments, defer clears into the next pass with "
                    "LOAD_OP_CLEAR, leave resolve sources in the transfer layout until the next "
                    "pass). Fewer passes matter on tile-based GPUs (Apple Silicon / MoltenVK). "
                    "false = one pass per attachment set change and a separate pass per clear.")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(ssx_native_debug_tiny_viewport, false, "SSX",
                    "Native renderer diagnostic (renders garbage): clamp every guest draw's "
                    "scissor to 1x1 pixel so rasterization and pixel shading nearly vanish while "
                    "vertex shading and primitive binning still run. Compare GPU time / fps "
                    "with it off to split vertex from pixel cost.")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(ssx_native_debug_null_ps, false, "SSX",
                    "Native renderer diagnostic (renders garbage): replace every guest pixel "
                    "shader with the translator's depth-only fragment shader, so draws write no "
                    "color, bind no pixel textures and skip alpha test. Vertex, raster and depth "
                    "work remain; compare with it off to measure translated pixel shader cost.")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ssx_resolution_scale, 1, "SSX",
                     "Native renderer: integer internal resolution scale (1, 2, or 3). "
                     "When explicitly set, overrides --ssx_resolution.")
    .range(1, 3)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(
    ssx_resolution, "720p", "SSX",
    "Native renderer: output resolution preset (720p, 1080p, 1440p, 2160p; "
    "1080p renders at 2x / 1440p and downscales to 1920x1080). "
    "Overridden if --ssx_resolution_scale is explicitly set.")
    .allowed({"720p", "1080p", "1440p", "2160p"})
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace ssx::native {

namespace {

// Precompiled SPIR-V compute shader (Vulkan 1.0, GLSL 450, glslangValidator):
//   layout(local_size_x = 16, local_size_y = 8) in;
//   layout(set = 0, binding = 0) uniform sampler2DArray src_tex;
//   layout(set = 0, binding = 1, rgb10_a2) uniform writeonly image2D dst_img;
//   layout(push_constant) uniform PresentConstants {
//     vec4 fallback_color; uvec2 extent; uvec2 src_extent; } pc;
//   void main() {
//     uvec2 p = gl_GlobalInvocationID.xy;
//     if (any(greaterThanEqual(p, pc.extent))) return;
//     vec4 c = pc.fallback_color;
//     if (pc.src_extent == pc.extent) {
//       c = vec4(texelFetch(src_tex, ivec3(ivec2(p), 0), 0).rgb, 1.0);
//     } else if (all(greaterThan(pc.src_extent, uvec2(0)))) {
//       vec2 uv = (vec2(p) + vec2(0.5)) / vec2(pc.extent);
//       c = vec4(textureLod(src_tex, vec3(uv, 0.0), 0.0).rgb, 1.0);
//     }
//     imageStore(dst_img, ivec2(p), c);
//   }
constexpr uint32_t kPresentCs[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x00000071, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x00000031, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000c,
    0x00060010, 0x00000004, 0x00000011, 0x00000010, 0x00000008, 0x00000001, 0x00030003, 0x00000002,
    0x000001c2, 0x00040005, 0x00000004, 0x6e69616d, 0x00000000, 0x00030005, 0x00000009, 0x00000070,
    0x00080005, 0x0000000c, 0x475f6c67, 0x61626f6c, 0x766e496c, 0x7461636f, 0x496e6f69, 0x00000044,
    0x00070005, 0x00000012, 0x73657250, 0x43746e65, 0x74736e6f, 0x73746e61, 0x00000000, 0x00070006,
    0x00000012, 0x00000000, 0x6c6c6166, 0x6b636162, 0x6c6f635f, 0x0000726f, 0x00050006, 0x00000012,
    0x00000001, 0x65747865, 0x0000746e, 0x00060006, 0x00000012, 0x00000002, 0x5f637273, 0x65747865,
    0x0000746e, 0x00030005, 0x00000014, 0x00006370, 0x00030005, 0x00000022, 0x00000063, 0x00040005,
    0x00000033, 0x5f637273, 0x00786574, 0x00030005, 0x00000050, 0x00007675, 0x00040005, 0x00000068,
    0x5f747364, 0x00676d69, 0x00040047, 0x0000000c, 0x0000000b, 0x0000001c, 0x00030047, 0x00000012,
    0x00000002, 0x00050048, 0x00000012, 0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x00000012,
    0x00000001, 0x00000023, 0x00000010, 0x00050048, 0x00000012, 0x00000002, 0x00000023, 0x00000018,
    0x00040047, 0x00000033, 0x00000021, 0x00000000, 0x00040047, 0x00000033, 0x00000022, 0x00000000,
    0x00030047, 0x00000068, 0x00000019, 0x00040047, 0x00000068, 0x00000021, 0x00000001, 0x00040047,
    0x00000068, 0x00000022, 0x00000000, 0x00040047, 0x00000070, 0x0000000b, 0x00000019, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000,
    0x00040017, 0x00000007, 0x00000006, 0x00000002, 0x00040020, 0x00000008, 0x00000007, 0x00000007,
    0x00040017, 0x0000000a, 0x00000006, 0x00000003, 0x00040020, 0x0000000b, 0x00000001, 0x0000000a,
    0x0004003b, 0x0000000b, 0x0000000c, 0x00000001, 0x00030016, 0x00000010, 0x00000020, 0x00040017,
    0x00000011, 0x00000010, 0x00000004, 0x0005001e, 0x00000012, 0x00000011, 0x00000007, 0x00000007,
    0x00040020, 0x00000013, 0x00000009, 0x00000012, 0x0004003b, 0x00000013, 0x00000014, 0x00000009,
    0x00040015, 0x00000015, 0x00000020, 0x00000001, 0x0004002b, 0x00000015, 0x00000016, 0x00000001,
    0x00040020, 0x00000017, 0x00000009, 0x00000007, 0x00020014, 0x0000001a, 0x00040017, 0x0000001b,
    0x0000001a, 0x00000002, 0x00040020, 0x00000021, 0x00000007, 0x00000011, 0x0004002b, 0x00000015,
    0x00000023, 0x00000000, 0x00040020, 0x00000024, 0x00000009, 0x00000011, 0x0004002b, 0x00000015,
    0x00000027, 0x00000002, 0x00090019, 0x00000030, 0x00000010, 0x00000001, 0x00000000, 0x00000001,
    0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x00000031, 0x00000030, 0x00040020, 0x00000032,
    0x00000000, 0x00000031, 0x0004003b, 0x00000032, 0x00000033, 0x00000000, 0x00040017, 0x00000036,
    0x00000015, 0x00000002, 0x00040017, 0x00000038, 0x00000015, 0x00000003, 0x00040017, 0x0000003e,
    0x00000010, 0x00000003, 0x0004002b, 0x00000010, 0x00000040, 0x3f800000, 0x0004002b, 0x00000006,
    0x00000048, 0x00000000, 0x0005002c, 0x00000007, 0x00000049, 0x00000048, 0x00000048, 0x00040017,
    0x0000004e, 0x00000010, 0x00000002, 0x00040020, 0x0000004f, 0x00000007, 0x0000004e, 0x0004002b,
    0x00000010, 0x00000053, 0x3f000000, 0x0005002c, 0x0000004e, 0x00000054, 0x00000053, 0x00000053,
    0x0004002b, 0x00000010, 0x0000005c, 0x00000000, 0x00090019, 0x00000066, 0x00000010, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000002, 0x0000000b, 0x00040020, 0x00000067, 0x00000000,
    0x00000066, 0x0004003b, 0x00000067, 0x00000068, 0x00000000, 0x0004002b, 0x00000006, 0x0000006d,
    0x00000010, 0x0004002b, 0x00000006, 0x0000006e, 0x00000008, 0x0004002b, 0x00000006, 0x0000006f,
    0x00000001, 0x0006002c, 0x0000000a, 0x00000070, 0x0000006d, 0x0000006e, 0x0000006f, 0x00050036,
    0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003b, 0x00000008,
    0x00000009, 0x00000007, 0x0004003b, 0x00000021, 0x00000022, 0x00000007, 0x0004003b, 0x0000004f,
    0x00000050, 0x00000007, 0x0004003d, 0x0000000a, 0x0000000d, 0x0000000c, 0x0007004f, 0x00000007,
    0x0000000e, 0x0000000d, 0x0000000d, 0x00000000, 0x00000001, 0x0003003e, 0x00000009, 0x0000000e,
    0x0004003d, 0x00000007, 0x0000000f, 0x00000009, 0x00050041, 0x00000017, 0x00000018, 0x00000014,
    0x00000016, 0x0004003d, 0x00000007, 0x00000019, 0x00000018, 0x000500ae, 0x0000001b, 0x0000001c,
    0x0000000f, 0x00000019, 0x0004009a, 0x0000001a, 0x0000001d, 0x0000001c, 0x000300f7, 0x0000001f,
    0x00000000, 0x000400fa, 0x0000001d, 0x0000001e, 0x0000001f, 0x000200f8, 0x0000001e, 0x000100fd,
    0x000200f8, 0x0000001f, 0x00050041, 0x00000024, 0x00000025, 0x00000014, 0x00000023, 0x0004003d,
    0x00000011, 0x00000026, 0x00000025, 0x0003003e, 0x00000022, 0x00000026, 0x00050041, 0x00000017,
    0x00000028, 0x00000014, 0x00000027, 0x0004003d, 0x00000007, 0x00000029, 0x00000028, 0x00050041,
    0x00000017, 0x0000002a, 0x00000014, 0x00000016, 0x0004003d, 0x00000007, 0x0000002b, 0x0000002a,
    0x000500aa, 0x0000001b, 0x0000002c, 0x00000029, 0x0000002b, 0x0004009b, 0x0000001a, 0x0000002d,
    0x0000002c, 0x000300f7, 0x0000002f, 0x00000000, 0x000400fa, 0x0000002d, 0x0000002e, 0x00000045,
    0x000200f8, 0x0000002e, 0x0004003d, 0x00000031, 0x00000034, 0x00000033, 0x0004003d, 0x00000007,
    0x00000035, 0x00000009, 0x0004007c, 0x00000036, 0x00000037, 0x00000035, 0x00050051, 0x00000015,
    0x00000039, 0x00000037, 0x00000000, 0x00050051, 0x00000015, 0x0000003a, 0x00000037, 0x00000001,
    0x00060050, 0x00000038, 0x0000003b, 0x00000039, 0x0000003a, 0x00000023, 0x00040064, 0x00000030,
    0x0000003c, 0x00000034, 0x0007005f, 0x00000011, 0x0000003d, 0x0000003c, 0x0000003b, 0x00000002,
    0x00000023, 0x0008004f, 0x0000003e, 0x0000003f, 0x0000003d, 0x0000003d, 0x00000000, 0x00000001,
    0x00000002, 0x00050051, 0x00000010, 0x00000041, 0x0000003f, 0x00000000, 0x00050051, 0x00000010,
    0x00000042, 0x0000003f, 0x00000001, 0x00050051, 0x00000010, 0x00000043, 0x0000003f, 0x00000002,
    0x00070050, 0x00000011, 0x00000044, 0x00000041, 0x00000042, 0x00000043, 0x00000040, 0x0003003e,
    0x00000022, 0x00000044, 0x000200f9, 0x0000002f, 0x000200f8, 0x00000045, 0x00050041, 0x00000017,
    0x00000046, 0x00000014, 0x00000027, 0x0004003d, 0x00000007, 0x00000047, 0x00000046, 0x000500ac,
    0x0000001b, 0x0000004a, 0x00000047, 0x00000049, 0x0004009b, 0x0000001a, 0x0000004b, 0x0000004a,
    0x000300f7, 0x0000004d, 0x00000000, 0x000400fa, 0x0000004b, 0x0000004c, 0x0000004d, 0x000200f8,
    0x0000004c, 0x0004003d, 0x00000007, 0x00000051, 0x00000009, 0x00040070, 0x0000004e, 0x00000052,
    0x00000051, 0x00050081, 0x0000004e, 0x00000055, 0x00000052, 0x00000054, 0x00050041, 0x00000017,
    0x00000056, 0x00000014, 0x00000016, 0x0004003d, 0x00000007, 0x00000057, 0x00000056, 0x00040070,
    0x0000004e, 0x00000058, 0x00000057, 0x00050088, 0x0000004e, 0x00000059, 0x00000055, 0x00000058,
    0x0003003e, 0x00000050, 0x00000059, 0x0004003d, 0x00000031, 0x0000005a, 0x00000033, 0x0004003d,
    0x0000004e, 0x0000005b, 0x00000050, 0x00050051, 0x00000010, 0x0000005d, 0x0000005b, 0x00000000,
    0x00050051, 0x00000010, 0x0000005e, 0x0000005b, 0x00000001, 0x00060050, 0x0000003e, 0x0000005f,
    0x0000005d, 0x0000005e, 0x0000005c, 0x00070058, 0x00000011, 0x00000060, 0x0000005a, 0x0000005f,
    0x00000002, 0x0000005c, 0x0008004f, 0x0000003e, 0x00000061, 0x00000060, 0x00000060, 0x00000000,
    0x00000001, 0x00000002, 0x00050051, 0x00000010, 0x00000062, 0x00000061, 0x00000000, 0x00050051,
    0x00000010, 0x00000063, 0x00000061, 0x00000001, 0x00050051, 0x00000010, 0x00000064, 0x00000061,
    0x00000002, 0x00070050, 0x00000011, 0x00000065, 0x00000062, 0x00000063, 0x00000064, 0x00000040,
    0x0003003e, 0x00000022, 0x00000065, 0x000200f9, 0x0000004d, 0x000200f8, 0x0000004d, 0x000200f9,
    0x0000002f, 0x000200f8, 0x0000002f, 0x0004003d, 0x00000066, 0x00000069, 0x00000068, 0x0004003d,
    0x00000007, 0x0000006a, 0x00000009, 0x0004007c, 0x00000036, 0x0000006b, 0x0000006a, 0x0004003d,
    0x00000011, 0x0000006c, 0x00000022, 0x00040063, 0x00000069, 0x0000006b, 0x0000006c, 0x000100fd,
    0x00010038,
};

struct PresentPushConstants {
  float fallback_color[4];
  uint32_t extent[2];
  uint32_t src_extent[2];
};
static_assert(sizeof(PresentPushConstants) == 32);

// Solid cobalt-blue fallback so frames without a frontbuffer resolve are
// unmistakably distinct from an uninitialized / black window border.
constexpr float kFallbackClearColor[4] = {0.10f, 0.24f, 0.48f, 1.0f};

inline bool IsPlausibleGuestAddr(uint32_t addr) noexcept { return addr >= 0x10000u; }

inline uint32_t LoadGuestU32(uint8_t* base, uint32_t addr) noexcept {
  return rex::memory::load_and_swap<uint32_t>(rex::memory::GuestPtr<const void*>(base, addr));
}

inline void StoreGuestU32(uint8_t* base, uint32_t addr, uint32_t value) noexcept {
  rex::memory::store_and_swap<uint32_t>(rex::memory::GuestPtr(base, addr), value);
}

}  // namespace

NativeRenderer& NativeRenderer::Get() {
  static NativeRenderer instance;
  return instance;
}

bool NativeRenderer::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                                rex::ui::vulkan::VulkanPresenter* presenter) {
  std::lock_guard lock(gpu_mutex_);
  if (initialized_) {
    return true;
  }
  if (!vulkan_device) {
    return false;
  }

  vulkan_device_ = vulkan_device;
  presenter_ = presenter;
  perf_on_ = REXCVAR_GET(ssx_native_perf_stats);
  pass_merge_ = REXCVAR_GET(ssx_native_pass_merge);
  debug_tiny_viewport_ = REXCVAR_GET(ssx_native_debug_tiny_viewport);
  if (debug_tiny_viewport_) {
    REXLOG_WARN("NativeRenderer: --ssx_native_debug_tiny_viewport: all draws use a 1x1 scissor");
  }
  perf_window_start_ns_ = perf_on_ ? PerfNowNs() : 0;
  aniso_override_ = REXCVAR_GET(ssx_native_anisotropic_override);
  submission_tracker_ =
      std::make_unique<rex::ui::vulkan::VulkanSubmissionTracker>(vulkan_device_);
  if (!ExtraVk().Load(vulkan_device_)) {
    return false;
  }
  // Creates no resources (and logs nothing) when --ssx_native_gpu_timing is off.
  GpuTiming().Initialize(vulkan_device_, kSubmissionSlotCount);
  uniform_alignment_ =
      std::max<VkDeviceSize>(vulkan_device_->properties().minUniformBufferOffsetAlignment, 16);

  const bool explicit_scale =
      rex::cvar::GetFlagSource("ssx_resolution_scale") != rex::cvar::Source::kDefault;
  const std::string& res_preset = REXCVAR_GET(ssx_resolution);
  present_override_w_ = 0;
  present_override_h_ = 0;
  if (explicit_scale) {
    render_scale_ = uint32_t(std::clamp(REXCVAR_GET(ssx_resolution_scale), 1, 3));
  } else if (res_preset == "1080p") {
    render_scale_ = 2u;
    present_override_w_ = 1920u;
    present_override_h_ = 1080u;
  } else if (res_preset == "1440p") {
    render_scale_ = 2u;
  } else if (res_preset == "2160p") {
    render_scale_ = 3u;
  } else {
    render_scale_ = 1u;
  }

  if (!texture_manager_) {
    texture_manager_ = std::make_unique<TextureManager>();
  }
  if (!texture_manager_->Initialize(vulkan_device_, submission_tracker_.get(), render_scale_)) {
    REXLOG_ERROR("NativeRenderer: Failed to initialize TextureManager");
    return false;
  }
  texture_manager_->SetPreRecordHook([this]() { EndRenderingLocked(PassEnd::kTextureLoad); });
  texture_manager_->SetNarrowResolveBarriers(pass_merge_);

  const uint32_t shared_memory_binding_count =
      uint32_t(1) << rex::graphics::SpirvShaderTranslator::GetSharedMemoryStorageBufferCountLog2(
          vulkan_device_->properties().maxStorageBufferRange);
  pipeline_cache_ = std::make_unique<PipelineCache>();
  if (!pipeline_cache_->Initialize(vulkan_device_, shared_memory_binding_count)) {
    REXLOG_ERROR("NativeRenderer: Failed to initialize PipelineCache");
    return false;
  }
  buffer_manager_ = std::make_unique<BufferManager>();
  if (!buffer_manager_->Initialize(vulkan_device_, kSubmissionSlotCount, kRingSlotSize)) {
    REXLOG_ERROR("NativeRenderer: Failed to initialize BufferManager");
    return false;
  }
  if (memory_) {
    AttachMemoryLocked(memory_);
  }
  render_target_manager_ = std::make_unique<RenderTargetManager>();
  render_target_manager_->Initialize(vulkan_device_, render_scale_);
  state_decoder_ = std::make_unique<StateDecoder>();

  if (!CreateSubmissionResources() || !CreateNullImages() || !CreatePresentPipeline()) {
    return false;
  }

  draws_supported_ = vulkan_device_->properties().dynamicRendering;
  if (!draws_supported_) {
    REXLOG_ERROR(
        "NativeRenderer: VK_KHR_dynamic_rendering is unavailable; guest draws are disabled "
        "(only the clear color will be presented)");
  }

  initialized_ = true;
  ShaderManager::Get().Initialize(vulkan_device_, render_scale_, render_scale_);
  REXLOG_INFO(
      "NativeRenderer: Initialized (scale={}x, preset={}, present={}x{}, dynamic_rendering={}, "
      "shared_memory_bindings={}, ring={} x {} MiB, draws={})",
      render_scale_, explicit_scale ? "explicit_scale" : res_preset,
      present_override_w_ ? present_override_w_ : 1280u * render_scale_,
      present_override_h_ ? present_override_h_ : 720u * render_scale_, draws_supported_,
      shared_memory_binding_count, kSubmissionSlotCount, kRingSlotSize >> 20,
      REXCVAR_GET(ssx_native_draws));
  return true;
}

bool NativeRenderer::CreateSubmissionResources() {
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  // Persistent pool: per-slot shared-memory + constants sets.
  const uint32_t shared_count = pipeline_cache_->shared_memory_binding_count();
  std::array<VkDescriptorPoolSize, 2> persistent_sizes{};
  persistent_sizes[0] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, shared_count * kSubmissionSlotCount};
  persistent_sizes[1] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                         rex::graphics::SpirvShaderTranslator::kConstantBufferCount *
                             kSubmissionSlotCount};
  VkDescriptorPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_info.maxSets = 2 * kSubmissionSlotCount;
  pool_info.poolSizeCount = uint32_t(persistent_sizes.size());
  pool_info.pPoolSizes = persistent_sizes.data();
  if (dfn.vkCreateDescriptorPool(device, &pool_info, nullptr, &persistent_pool_) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create the persistent descriptor pool");
    return false;
  }

  using rex::graphics::SpirvShaderTranslator;
  const VkDeviceSize constant_ranges[SpirvShaderTranslator::kConstantBufferCount] = {
      sizeof(SpirvShaderTranslator::SystemConstants), 256 * 16, 256 * 16, 40 * 4, 192 * 4};

  for (uint32_t i = 0; i < kSubmissionSlotCount; ++i) {
    SubmissionSlot& slot = slots_[i];
    VkCommandPoolCreateInfo cmd_pool_info{};
    cmd_pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cmd_pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cmd_pool_info.queueFamilyIndex = vulkan_device_->queue_family_graphics_compute();
    if (dfn.vkCreateCommandPool(device, &cmd_pool_info, nullptr, &slot.pool) != VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer: Failed to create a command pool");
      return false;
    }
    VkCommandBufferAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc_info.commandPool = slot.pool;
    alloc_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc_info.commandBufferCount = 1;
    if (dfn.vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd) != VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer: Failed to allocate a command buffer");
      return false;
    }

    std::array<VkDescriptorPoolSize, 4> transient_sizes{};
    transient_sizes[0] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 32768};
    transient_sizes[1] = {VK_DESCRIPTOR_TYPE_SAMPLER, 32768};
    transient_sizes[2] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16};
    transient_sizes[3] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16};
    VkDescriptorPoolCreateInfo transient_info{};
    transient_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    transient_info.maxSets = 16384;
    transient_info.poolSizeCount = uint32_t(transient_sizes.size());
    transient_info.pPoolSizes = transient_sizes.data();
    if (dfn.vkCreateDescriptorPool(device, &transient_info, nullptr, &slot.transient_pool) !=
        VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer: Failed to create a transient descriptor pool");
      return false;
    }

    VkDescriptorSetLayout layouts[2] = {pipeline_cache_->shared_memory_layout(),
                                        pipeline_cache_->constants_layout()};
    VkDescriptorSet sets[2] = {};
    VkDescriptorSetAllocateInfo set_info{};
    set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    set_info.descriptorPool = persistent_pool_;
    set_info.descriptorSetCount = 2;
    set_info.pSetLayouts = layouts;
    if (dfn.vkAllocateDescriptorSets(device, &set_info, sets) != VK_SUCCESS) {
      REXLOG_ERROR("NativeRenderer: Failed to allocate persistent descriptor sets");
      return false;
    }
    slot.shared_memory_set = sets[0];
    slot.constants_set = sets[1];

    const VkBuffer vb_heap = buffer_manager_->vb_heap_buffer();
    const VkDeviceSize vb_size = buffer_manager_->vb_heap_size();
    const VkDeviceSize max_ssbo = vulkan_device_->properties().maxStorageBufferRange;
    std::vector<VkDescriptorBufferInfo> shared_infos(shared_count);
    if (shared_count == 4u) {
      constexpr VkDeviceSize kPerBinding = 128ull * 1024ull * 1024ull;
      for (uint32_t b = 0; b < shared_count; ++b) {
        const VkDeviceSize off = VkDeviceSize(b) * kPerBinding;
        if (off < vb_size) {
          shared_infos[b] = {vb_heap, off, std::min(vb_size - off, std::min(kPerBinding, max_ssbo))};
        } else {
          shared_infos[b] = {vb_heap, 0, 16};
        }
      }
    } else {
      const VkDeviceSize shared_range = std::min(vb_size, max_ssbo);
      for (auto& info : shared_infos) {
        info = {vb_heap, 0, shared_range};
      }
    }
    const VkBuffer ring = buffer_manager_->slot_buffer(i);
    std::array<VkDescriptorBufferInfo, SpirvShaderTranslator::kConstantBufferCount> const_infos{};
    for (uint32_t c = 0; c < SpirvShaderTranslator::kConstantBufferCount; ++c) {
      const_infos[c].buffer = ring;
      const_infos[c].offset = 0;
      const_infos[c].range = constant_ranges[c];
    }
    std::array<VkWriteDescriptorSet, 1 + SpirvShaderTranslator::kConstantBufferCount> writes{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = slot.shared_memory_set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = shared_count;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[0].pBufferInfo = shared_infos.data();
    for (uint32_t c = 0; c < SpirvShaderTranslator::kConstantBufferCount; ++c) {
      VkWriteDescriptorSet& w = writes[1u + c];
      w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      w.dstSet = slot.constants_set;
      w.dstBinding = c;
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
      w.pBufferInfo = &const_infos[c];
    }
    dfn.vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
  }
  return true;
}

bool NativeRenderer::CreateNullImages() {
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  auto create = [&](NullImage& out, VkImageType type, VkImageViewType view_type, uint32_t layers,
                    VkImageCreateFlags flags) -> bool {
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.flags = flags;
    info.imageType = type;
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.extent = {1, 1, 1};
    info.mipLevels = 1;
    info.arrayLayers = layers;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
            vulkan_device_, info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, out.image,
            out.memory)) {
      return false;
    }
    VkImageViewCreateInfo view_info{};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.image = out.image;
    view_info.viewType = view_type;
    view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_info.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    return dfn.vkCreateImageView(device, &view_info, nullptr, &out.view) == VK_SUCCESS;
  };
  if (!create(null_2d_array_, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1, 0) ||
      !create(null_3d_, VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D, 1, 0) ||
      !create(null_cube_, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, 6,
              VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) {
    REXLOG_ERROR("NativeRenderer: Failed to create null texture images");
    return false;
  }
  null_images_initialized_ = false;
  return true;
}

bool NativeRenderer::CreatePresentPipeline() {
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  bindings[1].binding = 1;
  bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  bindings[1].descriptorCount = 1;
  bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutCreateInfo set_info{};
  set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  set_info.bindingCount = uint32_t(bindings.size());
  set_info.pBindings = bindings.data();
  if (dfn.vkCreateDescriptorSetLayout(device, &set_info, nullptr, &present_set_layout_) !=
      VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create the present descriptor set layout");
    return false;
  }
  VkPushConstantRange push{};
  push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push.size = sizeof(PresentPushConstants);
  VkPipelineLayoutCreateInfo layout_info{};
  layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &present_set_layout_;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &push;
  if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &present_pipeline_layout_) !=
      VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create the present pipeline layout");
    return false;
  }
  present_pipeline_ = rex::ui::vulkan::util::CreateComputePipeline(
      vulkan_device_, present_pipeline_layout_, kPresentCs, sizeof(kPresentCs));
  if (present_pipeline_ == VK_NULL_HANDLE) {
    REXLOG_ERROR("NativeRenderer: Failed to create the present compute pipeline");
    return false;
  }
  VkSamplerCreateInfo sampler_info{};
  sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  sampler_info.magFilter = VK_FILTER_LINEAR;
  sampler_info.minFilter = VK_FILTER_LINEAR;
  sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.maxLod = VK_LOD_CLAMP_NONE;
  if (dfn.vkCreateSampler(device, &sampler_info, nullptr, &present_sampler_) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: Failed to create the present sampler");
    return false;
  }
  return true;
}

void NativeRenderer::InitializeShaderStorage(const std::filesystem::path& cache_root) {
  std::lock_guard lock(gpu_mutex_);
  if (!initialized_ || !pipeline_cache_) {
    return;
  }
  const std::string& dir_cvar = REXCVAR_GET(ssx_native_shader_cache_dir);
  std::filesystem::path dir;
  if (!dir_cvar.empty()) {
    dir = dir_cvar;
  } else if (!cache_root.empty()) {
    dir = cache_root / "native_vulkan";
  }
  if (dir.empty()) {
    REXLOG_INFO("NativeRenderer: no cache directory; persistent shader cache disabled");
    return;
  }
  ShaderStorage::Get().Start(dir, vulkan_device_, pipeline_cache_.get(), render_scale_);
}

void NativeRenderer::FlushForExit() {
  if (exit_flushed_.exchange(true)) {
    return;
  }
  uint64_t worst_ns, slow_frames, hitch_frames;
  {
    std::lock_guard lock(gpu_mutex_);
    worst_ns = run_worst_frame_ns_;
    slow_frames = run_slow_frames_;
    hitch_frames = run_hitch_frames_;
  }
  const GuestCreationSnapshot c = GuestCreationSnapshot::Take();
  REXLOG_INFO(
      "NativeRenderer creation summary (guest thread): translations={} ({:.1f} ms), "
      "shader modules={} ({:.1f} ms), pipelines={} ({:.1f} ms); pre-warm hits: "
      "translations={} pipelines={}; worst frame={:.1f} ms, frames >20 ms={}, hitch frames "
      "(>50 ms with creation work)={}",
      c.translations, double(c.translate_ns) * 1e-6, c.modules, double(c.module_ns) * 1e-6,
      c.pipelines, double(c.pipeline_ns) * 1e-6, c.prewarm_shader_hits, c.prewarm_pipeline_hits,
      double(worst_ns) * 1e-6, slow_frames, hitch_frames);
  // Joins the pre-warm workers (they touch ShaderManager / PipelineCache) and saves.
  ShaderStorage::Get().Stop();
}

void NativeRenderer::Shutdown() {
  {
    std::lock_guard async_lock(async_mutex_);
    pending_async_tokens_.clear();
  }
  async_cv_.notify_all();

  FlushForExit();
  ShaderManager::Get().Shutdown();

  std::lock_guard lock(gpu_mutex_);
  if (!vulkan_device_) {
    return;
  }

  if (cmd_open_) {
    SubmitLocked();
  }
  if (submission_tracker_) {
    submission_tracker_->AwaitAllSubmissionsCompletion();
  }
  GpuTiming().CollectAll();
  GpuTiming().Shutdown();
  if (texture_manager_) {
    texture_manager_->SetPreRecordHook(nullptr);
    texture_manager_->Shutdown();
  }

  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  write_watcher_.Detach();
  for (auto& entry : draw_shader_cache_) {
    entry = DrawShaderEntry{};
  }
  last_color_rt_ = nullptr;
  last_depth_rt_ = nullptr;
  tex_set_cache_.fill({});
  tex_set_cache_gen_ = 1;

  if (render_target_manager_) {
    render_target_manager_->Shutdown();
  }
  if (pipeline_cache_) {
    pipeline_cache_->Shutdown();
  }
  if (buffer_manager_) {
    buffer_manager_->Shutdown();
  }
  for (NullImage* img : {&null_2d_array_, &null_3d_, &null_cube_}) {
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, img->view);
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, img->image);
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, img->memory);
  }
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, present_sampler_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, present_pipeline_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                              present_pipeline_layout_);
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                              present_set_layout_);
  for (SubmissionSlot& slot : slots_) {
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                                slot.transient_pool);
    slot.cmd = VK_NULL_HANDLE;
    slot.submission_index = 0;
    rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyCommandPool, device, slot.pool);
  }
  rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                              persistent_pool_);
  if (submission_tracker_) {
    submission_tracker_->Shutdown();
    submission_tracker_.reset();
  }

  pending_fences_.clear();
  presenter_ = nullptr;
  vulkan_device_ = nullptr;
  initialized_ = false;
}

// ---------------------------------------------------------------------------
// Command buffer / submission management
// ---------------------------------------------------------------------------

bool NativeRenderer::BeginCommandsLocked() {
  if (cmd_open_) {
    return true;
  }
  if (!initialized_) {
    return false;
  }
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  current_slot_ = (current_slot_ + 1) % kSubmissionSlotCount;
  SubmissionSlot& slot = slots_[current_slot_];
  if (slot.submission_index > 0) {
    submission_tracker_->AwaitSubmissionCompletion(slot.submission_index);
    // The fence has completed; read the slot's GPU timestamps without WAIT.
    GpuTiming().Collect(current_slot_);
  }
  if (dfn.vkResetCommandPool(device, slot.pool, 0) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: vkResetCommandPool failed");
    return false;
  }
  if (dfn.vkResetDescriptorPool(device, slot.transient_pool, 0) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: vkResetDescriptorPool failed");
    return false;
  }
  open_submission_ = submission_tracker_->GetCurrentSubmission();
  completed_submission_ = submission_tracker_->UpdateAndGetCompletedSubmission();
  buffer_manager_->BeginSlot(current_slot_, completed_submission_, open_submission_, frame_index_);
  InvalidateConstantCachesLocked();
  recorded_ = RecordedDrawState{};
  bound_index_buffer_ = VK_NULL_HANDLE;
  bound_index_type_ = VK_INDEX_TYPE_MAX_ENUM;
  if (++tex_set_cache_gen_ == 0u) {
    tex_set_cache_.fill({});
    tex_set_cache_gen_ = 1u;
  }
  last_float_upload_[0].submission = 0;
  last_float_upload_[1].submission = 0;

  VkCommandBufferBeginInfo begin_info{};
  begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (dfn.vkBeginCommandBuffer(slot.cmd, &begin_info) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: vkBeginCommandBuffer failed");
    return false;
  }
  cmd_open_ = true;
  rendering_active_ = false;
  pending_clear_.valid = false;
  active_color_ = nullptr;
  active_depth_ = nullptr;
  active_color_written_ = false;
  active_depth_written_ = false;
  current_pass_draws_ = 0;
  GpuTiming().BeginSubmission(current_slot_, slot.cmd);

  if (!null_images_initialized_) {
    std::array<VkImageMemoryBarrier, 3> barriers{};
    NullImage* imgs[3] = {&null_2d_array_, &null_3d_, &null_cube_};
    for (uint32_t i = 0; i < 3; ++i) {
      barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      barriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      barriers[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barriers[i].image = imgs[i]->image;
      barriers[i].subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    }
    dfn.vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                             uint32_t(barriers.size()), barriers.data());
    VkClearColorValue zero{};
    for (uint32_t i = 0; i < 3; ++i) {
      dfn.vkCmdClearColorImage(slot.cmd, imgs[i]->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               &zero, 1, &barriers[i].subresourceRange);
      barriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      barriers[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barriers[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    dfn.vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                             uint32_t(barriers.size()), barriers.data());
    null_images_initialized_ = true;
  }
  return true;
}

void NativeRenderer::EndRenderingLocked(PassEnd reason) {
  if (pending_clear_.valid) {
    // Nothing folded the clear into a draw pass: give it its own pass now, before
    // whatever needs the pass ended records its commands.
    const PendingClear clears = pending_clear_;
    pending_clear_.valid = false;
    BeginRenderingCoreLocked(clears.color, clears.clear_color, AliasOp::kDrawPossibleOverwrite,
                             clears.depth, clears.clear_depth, clears.stencil_written, &clears);
  }
  if (!rendering_active_) {
    return;
  }
  const VkCommandBuffer cmd = slots_[current_slot_].cmd;
  vulkan_device_->functions().vkCmdEndRendering(cmd);
  if (perf_on_) {
    ++perf_.pass_ends[size_t(reason)];
    if (current_pass_draws_ == 0) {
      ++perf_.empty_passes;
    }
  }
  // GPU timestamp after the pass ends (never inside dynamic rendering, so it
  // also works on MoltenVK). A pass with no draws is attributed to clears.
  GpuTiming().End(cmd, current_pass_draws_);
  current_pass_draws_ = 0;
  rendering_active_ = false;
  active_color_written_ = false;
  active_depth_written_ = false;
}

bool NativeRenderer::SubmitLocked() {
  if (!cmd_open_) {
    return true;
  }
  EndRenderingLocked(PassEnd::kSubmit);
  // Write the frame-end timestamp before vkEndCommandBuffer.
  GpuTiming().EndSubmission();
  const auto& dfn = vulkan_device_->functions();
  SubmissionSlot& slot = slots_[current_slot_];
  cmd_open_ = false;
  active_color_ = nullptr;
  active_depth_ = nullptr;
  active_color_written_ = false;
  active_depth_written_ = false;
  if (dfn.vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    GpuTiming().AbandonSubmission();
    REXLOG_ERROR("NativeRenderer: vkEndCommandBuffer failed");
    return false;
  }
  buffer_manager_->FlushSlot();

  const uint64_t submission_index = submission_tracker_->GetCurrentSubmission();
  auto fence_acq = submission_tracker_->AcquireFenceToAdvanceSubmission();
  if (!fence_acq.fence()) {
    GpuTiming().AbandonSubmission();
    fence_acq.SubmissionFailedOrDropped();
    REXLOG_ERROR("NativeRenderer: failed to acquire a submission fence");
    return false;
  }
  VkSubmitInfo submit_info{};
  submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &slot.cmd;
  VkResult res;
  {
    const auto queue_acq =
        vulkan_device_->AcquireQueue(vulkan_device_->queue_family_graphics_compute(), 0);
    res = dfn.vkQueueSubmit(queue_acq.queue(), 1, &submit_info, fence_acq.fence());
  }
  if (res != VK_SUCCESS) {
    GpuTiming().AbandonSubmission();
    fence_acq.SubmissionFailedOrDropped();
    REXLOG_ERROR("NativeRenderer: vkQueueSubmit failed ({})", int(res));
    return false;
  }
  slot.submission_index = submission_index;
  ++stats_.submissions;
  return true;
}

void NativeRenderer::InvalidateConstantCachesLocked() {
  for (ConstantUploadCache& cache : constant_caches_) {
    cache.valid = false;
  }
}

bool NativeRenderer::UploadConstantLocked(ConstantUploadCache& cache, const void* data,
                                          size_t size, uint32_t& offset_out) {
  static_assert(sizeof(rex::graphics::SpirvShaderTranslator::SystemConstants) <= 768u);
  if (cache.valid && cache.last_size == size &&
      std::memcmp(cache.last_bytes.data(), data, size) == 0) {
    offset_out = uint32_t(cache.last_offset);
    return true;
  }
  VkDeviceSize offset = 0;
  uint8_t* dst = buffer_manager_->Allocate(std::max<size_t>(size, 16), uniform_alignment_, offset);
  if (!dst) {
    return false;
  }
  std::memcpy(dst, data, size);
  perf_.constant_bytes += size;
  if (size <= cache.last_bytes.size()) {
    std::memcpy(cache.last_bytes.data(), data, size);
    cache.last_size = size;
    cache.last_offset = offset;
    cache.valid = true;
  } else {
    cache.valid = false;
  }
  offset_out = uint32_t(offset);
  return true;
}

namespace {

// Render area of a pass with these attachments (the smaller of the two extents).
VkExtent2D PassExtent(const RenderTarget* color, const RenderTarget* depth) {
  uint32_t width = UINT32_MAX, height = UINT32_MAX;
  for (const RenderTarget* rt : {color, depth}) {
    if (rt) {
      width = std::min(width, rt->width);
      height = std::min(height, rt->height);
    }
  }
  return {width, height};
}

// Whether two targets' EDRAM tile ranges (modulo the EDRAM size) intersect.
bool EdramRangesOverlap(const RenderTarget& a, const RenderTarget& b) {
  constexpr uint32_t kTileMask = rex::graphics::xenos::kEdramTileCount - 1u;
  const uint32_t a_count = a.edram_layout.tile_count;
  const uint32_t b_count = b.edram_layout.tile_count;
  if (!a_count || !b_count) {
    return false;
  }
  return ((b.edram_layout.base_tiles - a.edram_layout.base_tiles) & kTileMask) < a_count ||
         ((a.edram_layout.base_tiles - b.edram_layout.base_tiles) & kTileMask) < b_count;
}

}  // namespace

PassEnd NativeRenderer::ClassifyPassEndLocked(RenderTarget* color, RenderTarget* depth,
                                              RenderTarget* pass_color,
                                              RenderTarget* pass_depth) const {
  if (color == pass_color && depth == pass_depth) {
    return PassEnd::kSync;
  }
  const bool color_ok = !color || color == pass_color;
  const bool depth_ok = !depth || depth == pass_depth;
  if (color_ok && depth_ok) {
    return PassEnd::kSubset;
  }
  if ((!pass_color || color == pass_color) && (!pass_depth || depth == pass_depth)) {
    return PassEnd::kSuperset;
  }
  return PassEnd::kTargets;
}

bool NativeRenderer::WidenToCurrentPassLocked(RenderTarget*& color,
                                              RenderTarget*& depth) const {
  RenderTarget* pass_color;
  RenderTarget* pass_depth;
  if (rendering_active_) {
    pass_color = active_color_;
    pass_depth = active_depth_;
  } else if (pending_clear_.valid) {
    pass_color = pending_clear_.color;
    pass_depth = pending_clear_.depth;
  } else {
    return false;
  }
  if ((color && color != pass_color) || (depth && depth != pass_depth) ||
      (color == pass_color && depth == pass_depth)) {
    return false;
  }
  // The extra attachment is only carried along (not written), but beginning or keeping
  // the pass must not need an EDRAM transfer into it.
  if (!color && pass_color && render_target_manager_->NeedsSync(*pass_color)) {
    return false;
  }
  if (!depth && pass_depth && render_target_manager_->NeedsSync(*pass_depth)) {
    return false;
  }
  // The pass's render area must cover the needed targets, or their draws / clears
  // would be clipped (a depth buffer larger than the color target).
  const VkExtent2D area = PassExtent(pass_color, pass_depth);
  for (const RenderTarget* rt : {color, depth}) {
    if (rt && (area.width < rt->width || area.height < rt->height)) {
      return false;
    }
  }
  color = pass_color;
  depth = pass_depth;
  return true;
}

bool NativeRenderer::CanFoldPendingClearLocked(RenderTarget* color, RenderTarget* depth) const {
  const PendingClear& pc = pending_clear_;
  if ((pc.color && pc.color != color) || (pc.depth && pc.depth != depth)) {
    return false;
  }
  // Beginning the pass may first record EDRAM transfers into an attachment that needs
  // a sync. That is fine unless the attachment is one of the cleared targets (a partial
  // clear's preserved pixels) or the transfer could read a cleared target's tiles (the
  // clear has not executed yet): the ranges must not overlap.
  for (RenderTarget* rt : {color, depth}) {
    if (!rt || !render_target_manager_->NeedsSync(*rt)) {
      continue;
    }
    if (rt == pc.color || rt == pc.depth) {
      return false;
    }
    for (const RenderTarget* cleared : {pc.color, pc.depth}) {
      if (cleared && EdramRangesOverlap(*rt, *cleared)) {
        return false;
      }
    }
  }
  const VkExtent2D area = PassExtent(color, depth);
  return area.width != UINT32_MAX && uint32_t(pc.rect.offset.x) + pc.rect.extent.width <= area.width &&
         uint32_t(pc.rect.offset.y) + pc.rect.extent.height <= area.height;
}

bool NativeRenderer::BeginRenderingLocked(RenderTarget* color, bool color_written,
                                          AliasOp color_op, RenderTarget* depth,
                                          bool depth_written, bool stencil_written) {
  const bool depth_modified = depth_written || stencil_written;
  if (rendering_active_ && active_color_ == color && active_depth_ == depth &&
      (!color || !render_target_manager_->NeedsSync(*color)) &&
      (!depth || !render_target_manager_->NeedsSync(*depth))) {
    if (color && color_written && !active_color_written_) {
      render_target_manager_->MarkTilesWritten(*color, false);
      active_color_written_ = true;
    }
    if (depth && depth_modified && !active_depth_written_) {
      render_target_manager_->MarkTilesWritten(*depth, stencil_written);
      active_depth_written_ = true;
    } else if (depth && stencil_written) {
      depth->stencil_ever_written = true;
    }
    return true;
  }
  if (pending_clear_.valid && CanFoldPendingClearLocked(color, depth)) {
    // Begin the draw's pass with the deferred clear folded in.
    const PendingClear clears = pending_clear_;
    pending_clear_.valid = false;
    if (perf_on_) {
      ++perf_.folded_clears;
    }
    return BeginRenderingCoreLocked(color, color_written || (clears.clear_color && clears.color),
                                    color_op, depth, depth_written || clears.clear_depth,
                                    stencil_written || clears.stencil_written, &clears);
  }
  PassEnd reason = PassEnd::kOther;
  if (perf_on_) {
    if (rendering_active_) {
      reason = ClassifyPassEndLocked(color, depth, active_color_, active_depth_);
    } else if (pending_clear_.valid) {
      reason = ClassifyPassEndLocked(color, depth, pending_clear_.color, pending_clear_.depth);
    }
  }
  EndRenderingLocked(reason);
  return BeginRenderingCoreLocked(color, color_written, color_op, depth, depth_written,
                                  stencil_written, nullptr);
}

bool NativeRenderer::BeginRenderingCoreLocked(RenderTarget* color, bool color_written,
                                              AliasOp color_op, RenderTarget* depth,
                                              bool depth_written, bool stencil_written,
                                              const PendingClear* clears) {
  const bool depth_modified = depth_written || stencil_written;
  VkCommandBuffer cmd = slots_[current_slot_].cmd;
  VkDescriptorPool pool = slots_[current_slot_].transient_pool;
  if (depth) {
    render_target_manager_->PrepareForRender(*depth, depth_modified, stencil_written,
                                             AliasOp::kDrawRead, cmd, pool);
    render_target_manager_->TransitionToAttachment(*depth, cmd);
  }
  if (color) {
    render_target_manager_->PrepareForRender(*color, color_written, false, color_op, cmd, pool);
    render_target_manager_->TransitionToAttachment(*color, cmd);
  }
  uint32_t width = UINT32_MAX, height = UINT32_MAX;
  for (RenderTarget* rt : {color, depth}) {
    if (rt) {
      width = std::min(width, rt->width);
      height = std::min(height, rt->height);
    }
  }
  if (width == UINT32_MAX) {
    return false;
  }
  VkRenderingAttachmentInfo color_attachment{};
  color_attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
  VkRenderingAttachmentInfo depth_attachment{};
  depth_attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
  VkRenderingInfo info{};
  info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
  info.renderArea = {{0, 0}, {width, height}};
  info.layerCount = 1;
  // Folded clear: LOAD_OP_CLEAR for every aspect whose clear covers the whole
  // attachment (the render area is the whole image), vkCmdClearAttachments after the
  // pass begins for the rest.
  bool clear_full = false;
  if (clears) {
    clear_full = clears->rect.offset.x == 0 && clears->rect.offset.y == 0 &&
                 clears->rect.extent.width == width && clears->rect.extent.height == height;
  }
  auto covers_image = [&](const RenderTarget* rt) {
    return clear_full && rt->width == width && rt->height == height;
  };
  VkClearAttachment late_clears[2] = {};
  uint32_t late_clear_count = 0;
  VkRenderingAttachmentInfo stencil_attachment{};
  if (color) {
    color_attachment.imageView = color->view;
    color_attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (clears && clears->clear_color && clears->color == color) {
      if (covers_image(color)) {
        color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_attachment.clearValue.color = clears->color_value;
        if (perf_on_) {
          ++perf_.load_op_clears;
        }
      } else {
        VkClearAttachment& a = late_clears[late_clear_count++];
        a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        a.colorAttachment = 0;
        a.clearValue.color = clears->color_value;
      }
    }
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &color_attachment;
  }
  if (depth) {
    depth_attachment.imageView = depth->view;
    depth_attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    depth_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    stencil_attachment = depth_attachment;
    if (clears && clears->depth == depth && (clears->clear_depth || clears->clear_stencil)) {
      VkImageAspectFlags late_aspects = 0;
      if (clears->clear_depth) {
        if (covers_image(depth)) {
          depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
          depth_attachment.clearValue.depthStencil = clears->ds_value;
        } else {
          late_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
        }
      }
      if (clears->clear_stencil) {
        if (covers_image(depth)) {
          stencil_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
          stencil_attachment.clearValue.depthStencil = clears->ds_value;
        } else {
          late_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
      }
      if (late_aspects) {
        VkClearAttachment& a = late_clears[late_clear_count++];
        a.aspectMask = late_aspects;
        a.clearValue.depthStencil = clears->ds_value;
      }
      if (perf_on_ && late_aspects != ((clears->clear_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) |
                                       (clears->clear_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u))) {
        ++perf_.load_op_clears;
      }
    }
    info.pDepthAttachment = &depth_attachment;
    // Same image view and layout; only the load op may differ (depth-only clears).
    info.pStencilAttachment = &stencil_attachment;
  }
  if (GpuTiming().enabled()) {
    // Label: color size / format / MSAA, then depth size (only when it differs)
    // and depth format. The draw count is filled in when the pass ends.
    std::string pass_label;
    if (color) {
      pass_label = fmt::format(
          "{}x{} {}", color->guest_width, color->guest_height,
          rex::graphics::xenos::GetColorRenderTargetFormatName(
              rex::graphics::xenos::ColorRenderTargetFormat(color->key.format)));
      if (color->samples != VK_SAMPLE_COUNT_1_BIT) {
        pass_label += fmt::format(" {}x", uint32_t(color->samples));
      }
    }
    if (depth) {
      if (!pass_label.empty()) {
        pass_label += " ";
      }
      if (!color || depth->guest_width != color->guest_width ||
          depth->guest_height != color->guest_height) {
        pass_label += fmt::format("{}x{} ", depth->guest_width, depth->guest_height);
      }
      const char* depth_name = rex::graphics::xenos::GetDepthRenderTargetFormatName(
          rex::graphics::xenos::DepthRenderTargetFormat(depth->key.format));
      // SDK names are "kD24FS8" / "kD24S8"; use the D3D-style "D24FS8".
      if (depth_name[0] == 'k' && depth_name[1] >= 'A' && depth_name[1] <= 'Z') {
        ++depth_name;
      }
      pass_label += fmt::format("+{}", depth_name);
    }
    // Timestamp before the pass begins; EndRenderingLocked writes the matching
    // one after vkCmdEndRendering.
    GpuTiming().Begin(cmd, GpuCategory::kDrawPass, std::move(pass_label));
  }
  current_pass_draws_ = 0;
  vulkan_device_->functions().vkCmdBeginRendering(cmd, &info);
  ++perf_.render_passes;
  recorded_ = RecordedDrawState{};
  rendering_active_ = true;
  active_color_ = color;
  active_depth_ = depth;
  active_color_written_ = color && color_written;
  active_depth_written_ = depth && depth_modified;
  render_area_ = info.renderArea;
  if (late_clear_count) {
    VkClearRect clear_rect{};
    clear_rect.rect = clears->rect;
    clear_rect.baseArrayLayer = 0;
    clear_rect.layerCount = 1;
    vulkan_device_->functions().vkCmdClearAttachments(cmd, late_clear_count, late_clears, 1,
                                                      &clear_rect);
  }
  if (ShouldLogDrawsLocked()) {
    REXLOG_INFO("pass f{} begin c={} d={} {}x{}{}{}", frame_index_,
                color ? fmt::format("{}x{}@{}/f{}", color->guest_width, color->guest_height,
                                    color->key.edram_base, color->key.format)
                      : std::string("-"),
                depth ? fmt::format("{}x{}@{}/f{}", depth->guest_width, depth->guest_height,
                                    depth->key.edram_base, depth->key.format)
                      : std::string("-"),
                width, height, clears ? " +clear" : "",
                clears && late_clear_count == 0 ? "(load_op)" : "");
  }
  return true;
}

// ---------------------------------------------------------------------------
// Device, fences, constants
// ---------------------------------------------------------------------------

void NativeRenderer::OnCreateDevice(uint8_t* base, uint32_t device_addr) {
  if (!base || !IsPlausibleGuestAddr(device_addr)) {
    return;
  }
  device_addr_.store(device_addr, std::memory_order_release);

  SetVertexShaderConstantF(base, 0u, device_addr + 1920u, 256u);
  SetPixelShaderConstantF(base, 0u, device_addr + 6016u, 256u);

  std::lock_guard lock(gpu_mutex_);
  const uint32_t init_current = LoadGuestU32(base, device_addr + 11036u);
  current_fence_ = (init_current >= 2u) ? init_current : 2u;
  last_inserted_fence_ = current_fence_ - 1u;
  retired_fence_ = last_inserted_fence_;
  pending_fences_.clear();
  WriteGuestFenceStateLocked(base, device_addr);

  REXLOG_INFO(
      "NativeRenderer: Captured HAL D3DDevice at 0x{:08X} (initial current_fence={}, retired={})",
      device_addr, current_fence_, retired_fence_);
}

uint32_t NativeRenderer::ResolveDeviceAddr(uint8_t* base, uint32_t explicit_dev) const noexcept {
  if (IsPlausibleGuestAddr(explicit_dev)) {
    return explicit_dev;
  }
  const uint32_t cached = device_addr_.load(std::memory_order_acquire);
  if (IsPlausibleGuestAddr(cached)) {
    return cached;
  }
  if (base) {
    // User-mode global D3DDevice** at 0x820007FC (verified from sub_8232C210).
    const uint32_t ptr_slot = LoadGuestU32(base, 0x820007FCu);
    if (IsPlausibleGuestAddr(ptr_slot)) {
      const uint32_t dev = LoadGuestU32(base, ptr_slot);
      if (IsPlausibleGuestAddr(dev)) {
        return dev;
      }
    }
  }
  return 0;
}

void NativeRenderer::WriteGuestFenceStateLocked(uint8_t* base, uint32_t dev) noexcept {
  if (!base || !IsPlausibleGuestAddr(dev)) {
    return;
  }
  StoreGuestU32(base, dev + 11036u, current_fence_);
  StoreGuestU32(base, dev + 11056u, last_inserted_fence_);
  const uint32_t wb_addr = LoadGuestU32(base, dev + 11024u);
  if (IsPlausibleGuestAddr(wb_addr)) {
    StoreGuestU32(base, wb_addr, retired_fence_);
  }
}

void NativeRenderer::RefreshCompletedFencesLocked(uint8_t* base, uint32_t dev) {
  if (!submission_tracker_) {
    retired_fence_ = last_inserted_fence_;
    pending_fences_.clear();
    WriteGuestFenceStateLocked(base, dev);
    return;
  }

  const uint64_t completed_sub = submission_tracker_->UpdateAndGetCompletedSubmission();
  while (!pending_fences_.empty() && pending_fences_.front().second <= completed_sub) {
    retired_fence_ = pending_fences_.front().first;
    pending_fences_.pop_front();
  }
  WriteGuestFenceStateLocked(base, dev);
}

bool NativeRenderer::SubmitEmptyFenceSignalLocked() {
  if (!initialized_ || !vulkan_device_ || !submission_tracker_) {
    return false;
  }
  if (cmd_open_) {
    // The fence belongs to the open command buffer: flush it.
    return SubmitLocked();
  }
  const auto& dfn = vulkan_device_->functions();
  auto fence_acq = submission_tracker_->AcquireFenceToAdvanceSubmission();
  if (!fence_acq.fence()) {
    fence_acq.SubmissionFailedOrDropped();
    return false;
  }
  VkResult res;
  {
    const auto queue_acq =
        vulkan_device_->AcquireQueue(vulkan_device_->queue_family_graphics_compute(), 0);
    res = dfn.vkQueueSubmit(queue_acq.queue(), 0, nullptr, fence_acq.fence());
  }
  if (res != VK_SUCCESS) {
    fence_acq.SubmissionFailedOrDropped();
    REXLOG_ERROR("NativeRenderer: empty vkQueueSubmit failed ({})", int(res));
    return false;
  }
  return true;
}

uint32_t NativeRenderer::InsertFence(uint8_t* base, uint32_t dev) {
  PerfScope perf_scope(perf_on_, perf_, PerfStage::kFenceQuery);
  std::lock_guard lock(gpu_mutex_);
  dev = ResolveDeviceAddr(base, dev);
  const uint32_t fence = current_fence_++;
  last_inserted_fence_ = fence;
  if (submission_tracker_) {
    pending_fences_.emplace_back(fence, submission_tracker_->GetCurrentSubmission());
  } else {
    retired_fence_ = fence;
  }
  RefreshCompletedFencesLocked(base, dev);
  return fence;
}

uint32_t NativeRenderer::GetCurrentFence(uint8_t* base) {
  PerfScope perf_scope(perf_on_, perf_, PerfStage::kFenceQuery);
  std::lock_guard lock(gpu_mutex_);
  const uint32_t dev = ResolveDeviceAddr(base, 0);
  RefreshCompletedFencesLocked(base, dev);
  return current_fence_;
}

uint32_t NativeRenderer::IsFencePending(uint8_t* base, uint32_t fence) {
  if (fence == 0u) {
    return 0u;
  }
  PerfScope perf_scope(perf_on_, perf_, PerfStage::kFenceQuery);
  std::lock_guard lock(gpu_mutex_);
  const uint32_t dev = ResolveDeviceAddr(base, 0);
  if (fence == current_fence_) {
    const uint32_t f = current_fence_++;
    last_inserted_fence_ = f;
    if (submission_tracker_) {
      pending_fences_.emplace_back(f, submission_tracker_->GetCurrentSubmission());
    } else {
      retired_fence_ = f;
    }
  }

  // If the queried fence is waiting on an unsubmitted batch, flush it now so
  // callers polling IsFencePending without calling Swap/BlockOnFence make progress.
  if (submission_tracker_ && !pending_fences_.empty()) {
    const uint64_t cur_sub = submission_tracker_->GetCurrentSubmission();
    for (const auto& [f, sub] : pending_fences_) {
      if (f == fence && sub >= cur_sub) {
        ++perf_.fence_query_submits;
        SubmitEmptyFenceSignalLocked();
        break;
      }
    }
  }

  RefreshCompletedFencesLocked(base, dev);
  return ((current_fence_ - fence) < (current_fence_ - retired_fence_)) ? 1u : 0u;
}

void NativeRenderer::BlockOnFence(uint8_t* base, uint32_t fence) {
  if (fence == 0u) {
    return;
  }
  PerfScope perf_scope(perf_on_, perf_, PerfStage::kFenceWait);
  std::lock_guard lock(gpu_mutex_);
  const uint32_t dev = ResolveDeviceAddr(base, 0);
  if (fence == current_fence_) {
    const uint32_t f = current_fence_++;
    last_inserted_fence_ = f;
    if (submission_tracker_) {
      pending_fences_.emplace_back(f, submission_tracker_->GetCurrentSubmission());
    } else {
      retired_fence_ = f;
    }
  }

  RefreshCompletedFencesLocked(base, dev);
  if ((current_fence_ - fence) >= (current_fence_ - retired_fence_)) {
    return;
  }

  if (submission_tracker_) {
    uint64_t target_sub = 0;
    for (const auto& [f, sub] : pending_fences_) {
      target_sub = std::max(target_sub, sub);
      if (f == fence) {
        break;
      }
    }
    if (target_sub >= submission_tracker_->GetCurrentSubmission()) {
      SubmitEmptyFenceSignalLocked();
    }
    if (target_sub > 0) {
      submission_tracker_->AwaitSubmissionCompletion(target_sub);
    }
    RefreshCompletedFencesLocked(base, dev);
  }

  if ((current_fence_ - fence) < (current_fence_ - retired_fence_)) {
    retired_fence_ = fence;
    while (!pending_fences_.empty() &&
           ((current_fence_ - pending_fences_.front().first) >=
            (current_fence_ - retired_fence_))) {
      pending_fences_.pop_front();
    }
    WriteGuestFenceStateLocked(base, dev);
  }
}

void NativeRenderer::BlockUntilIdle(uint8_t* base, uint32_t dev) {
  PerfScope perf_scope(perf_on_, perf_, PerfStage::kFenceWait);
  std::lock_guard lock(gpu_mutex_);
  dev = ResolveDeviceAddr(base, dev);
  if (submission_tracker_) {
    if (cmd_open_ || (!pending_fences_.empty() &&
                      pending_fences_.back().second >= submission_tracker_->GetCurrentSubmission())) {
      SubmitEmptyFenceSignalLocked();
    }
    submission_tracker_->AwaitAllSubmissionsCompletion();
  }
  pending_fences_.clear();
  retired_fence_ = last_inserted_fence_;
  WriteGuestFenceStateLocked(base, dev);
}

uint64_t NativeRenderer::BlockOnAsyncResources(uint32_t flags) {
  // Bit 0x2 in D3DDevice_BlockOnAsyncResources is try-only / non-blocking poll.
  std::lock_guard lock(async_mutex_);
  const uint64_t token = next_async_token_++;
  if ((flags & 0x2u) == 0u) {
    pending_async_tokens_.insert(token);
  }
  return token;
}

void NativeRenderer::SignalAsyncResources(uint64_t token) {
  if (token == 0) {
    return;
  }
  {
    std::lock_guard lock(async_mutex_);
    pending_async_tokens_.erase(token);
  }
  async_cv_.notify_all();
}

void NativeRenderer::AwaitPendingAsyncResources() {
  std::unique_lock lock(async_mutex_);
  if (pending_async_tokens_.empty()) {
    return;
  }
  if (!async_cv_.wait_for(lock, std::chrono::milliseconds(20),
                          [this]() { return pending_async_tokens_.empty(); })) {
    pending_async_tokens_.clear();
  }
}

void NativeRenderer::SetVertexShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                                              uint32_t vec4_count) {
  if (!base || !IsPlausibleGuestAddr(ptr) || start_reg >= 256u || vec4_count == 0u) {
    return;
  }
  const uint32_t count = std::min(vec4_count, 256u - start_reg);
  const auto* src = rex::memory::GuestPtr<const uint32_t*>(base, ptr);
  rex::memory::copy_and_swap<uint32_t>(
      reinterpret_cast<uint32_t*>(vs_float_consts_[start_reg].data()), src, count * 4u);
  const uint32_t end_reg = start_reg + count;
  for (uint32_t w = start_reg >> 6; w <= ((end_reg - 1u) >> 6); ++w) {
    const uint32_t lo = w == (start_reg >> 6) ? (start_reg & 63u) : 0u;
    const uint32_t hi = w == ((end_reg - 1u) >> 6) ? (((end_reg - 1u) & 63u) + 1u) : 64u;
    const uint64_t mask = (hi - lo == 64u) ? ~0ull : (((uint64_t(1) << (hi - lo)) - 1ull) << lo);
    vs_float_dirty_[w] |= mask;
  }
}

void NativeRenderer::SetPixelShaderConstantF(uint8_t* base, uint32_t start_reg, uint32_t ptr,
                                             uint32_t vec4_count) {
  if (!base || !IsPlausibleGuestAddr(ptr) || start_reg >= 256u || vec4_count == 0u) {
    return;
  }
  const uint32_t count = std::min(vec4_count, 256u - start_reg);
  const auto* src = rex::memory::GuestPtr<const uint32_t*>(base, ptr);
  rex::memory::copy_and_swap<uint32_t>(
      reinterpret_cast<uint32_t*>(ps_float_consts_[start_reg].data()), src, count * 4u);
  const uint32_t end_reg = start_reg + count;
  for (uint32_t w = start_reg >> 6; w <= ((end_reg - 1u) >> 6); ++w) {
    const uint32_t lo = w == (start_reg >> 6) ? (start_reg & 63u) : 0u;
    const uint32_t hi = w == ((end_reg - 1u) >> 6) ? (((end_reg - 1u) & 63u) + 1u) : 64u;
    const uint64_t mask = (hi - lo == 64u) ? ~0ull : (((uint64_t(1) << (hi - lo)) - 1ull) << lo);
    ps_float_dirty_[w] |= mask;
  }
}

void NativeRenderer::SyncDirtyFloatConstants(uint8_t* base, uint32_t dev) {
  dev = ResolveDeviceAddr(base, dev);
  if (!base || !IsPlausibleGuestAddr(dev)) {
    return;
  }
  const uint64_t raw_vs = *rex::memory::GuestPtr<const uint64_t*>(
      base, dev + dev_offsets::kVsFloatDirtyMask);
  const uint64_t raw_ps = *rex::memory::GuestPtr<const uint64_t*>(
      base, dev + dev_offsets::kPsFloatDirtyMask);
  if ((raw_vs | raw_ps) == 0ull) {
    return;
  }

  auto sync_bank = [&](uint64_t mask, uint32_t mask_offset, uint32_t bank_offset,
                       std::array<std::array<float, 4>, 256>& dst,
                       std::array<uint64_t, 4>& dirty_bits,
                       std::atomic<uint64_t>& counter) {
    if (mask == 0ull) {
      return;
    }
    uint64_t remaining = mask;
    while (remaining != 0ull) {
      // sub_8233E980 uses cntlzd: MSB (block 0) corresponds to c0..c3.
      const uint32_t block = static_cast<uint32_t>(std::countl_zero(remaining));
      remaining &= ~(0x8000000000000000ull >> block);
      const uint32_t base_reg = block * 4u;
      const auto* src = rex::memory::GuestPtr<const uint32_t*>(
          base, dev + bank_offset + base_reg * 16u);
      rex::memory::copy_and_swap<uint32_t>(
          reinterpret_cast<uint32_t*>(dst[base_reg].data()), src, 16u);
      dirty_bits[base_reg >> 6] |= uint64_t(0xFull) << (base_reg & 63u);
      counter.fetch_add(1, std::memory_order_relaxed);
    }
    rex::memory::store_and_swap<uint64_t>(rex::memory::GuestPtr(base, dev + mask_offset), 0ull);
  };

  if (raw_vs != 0ull) {
    const uint64_t vs_dirty = rex::memory::load_and_swap<uint64_t>(&raw_vs);
    sync_bank(vs_dirty, dev_offsets::kVsFloatDirtyMask, dev_offsets::kVsFloatConstants,
              vs_float_consts_, vs_float_dirty_, inline_vs_const_syncs_);
  }
  if (raw_ps != 0ull) {
    const uint64_t ps_dirty = rex::memory::load_and_swap<uint64_t>(&raw_ps);
    sync_bank(ps_dirty, dev_offsets::kPsFloatDirtyMask, dev_offsets::kPsFloatConstants,
              ps_float_consts_, ps_float_dirty_, inline_ps_const_syncs_);
  }
}

void NativeRenderer::NotifyGuestBufferWrite() noexcept {
  if (buffer_manager_) {
    buffer_manager_->NotifyGuestBufferWrite();
  }
}

void NativeRenderer::OnSetPredication(uint8_t* base, uint32_t dev, uint32_t predication_select,
                                      uint32_t caller_lr) {
  if (base && IsPlausibleGuestAddr(dev) && predication_select == 0u) {
    StoreGuestU32(base, dev + 13092u, 0u);
  }
  bool first_time_for_pair = false;
  const bool log_diag = REXCVAR_GET(ssx_native_predication_diag);
  const uint64_t key = (uint64_t(predication_select) << 32) | caller_lr;
  {
    std::lock_guard lock(diag_mutex_);
    ++predication_r4_counts_[predication_select];
    ++predication_r4_lr_counts_[key];
    if (log_diag) {
      first_time_for_pair = predication_logged_pairs_.insert(key).second;
    }
  }
  if (first_time_for_pair) {
    if (predication_select == 0u) {
      REXLOG_INFO(
          "NativeRenderer [R8]: SetPredication r4=0x{:08X} dev=0x{:08X} (LR=0x{:08X})",
          predication_select, dev, caller_lr);
    } else {
      REXLOG_WARN(
          "NativeRenderer [R8]: SetPredication NON-ZERO r4=0x{:08X} dev=0x{:08X} (LR=0x{:08X})!",
          predication_select, dev, caller_lr);
    }
  }
}

void NativeRenderer::RecordDeadPathTrap(const char* name, uint32_t func_addr, uint32_t caller_lr) {
  dead_path_hits_.fetch_add(1, std::memory_order_relaxed);
  bool should_log = false;
  {
    std::lock_guard lock(diag_mutex_);
    should_log = warned_dead_paths_.insert(func_addr).second;
  }
  if (should_log) {
    REXLOG_ERROR("NativeRenderer DEAD-PATH TRAP: {} (0x{:08X}) called from LR=0x{:08X}!", name,
                 func_addr, caller_lr);
  }
}

// ---------------------------------------------------------------------------
// Present
// ---------------------------------------------------------------------------

bool NativeRenderer::PresentLocked(
    rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext& context, uint32_t width,
    uint32_t height, const TextureHandle* frontbuffer) {
  if (!BeginCommandsLocked()) {
    return false;
  }
  EndRenderingLocked(PassEnd::kSubmit);
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  SubmissionSlot& slot = slots_[current_slot_];
  VkCommandBuffer cmd = slot.cmd;

  VkDescriptorSet set = VK_NULL_HANDLE;
  VkDescriptorSetAllocateInfo alloc_info{};
  alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  alloc_info.descriptorPool = slot.transient_pool;
  alloc_info.descriptorSetCount = 1;
  alloc_info.pSetLayouts = &present_set_layout_;
  if (dfn.vkAllocateDescriptorSets(device, &alloc_info, &set) != VK_SUCCESS) {
    REXLOG_ERROR("NativeRenderer: failed to allocate the present descriptor set");
    return false;
  }
  const bool has_source = frontbuffer && frontbuffer->is_valid &&
                          frontbuffer->view_unsigned != VK_NULL_HANDLE &&
                          frontbuffer->dimension ==
                              rex::graphics::xenos::DataDimension::k2DOrStacked;
  VkDescriptorImageInfo src_info{};
  src_info.sampler = present_sampler_;
  src_info.imageView = has_source ? frontbuffer->view_unsigned : null_2d_array_.view;
  src_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorImageInfo dst_info{};
  dst_info.imageView = context.image_view();
  dst_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  std::array<VkWriteDescriptorSet, 2> writes{};
  writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[0].dstSet = set;
  writes[0].dstBinding = 0;
  writes[0].descriptorCount = 1;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  writes[0].pImageInfo = &src_info;
  writes[1] = writes[0];
  writes[1].dstBinding = 1;
  writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  writes[1].pImageInfo = &dst_info;
  dfn.vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);

  // GPU timestamp around the final composite compute pass (outside any render
  // pass at this point).
  const bool gpu_timing = GpuTiming().enabled();
  if (gpu_timing) {
    GpuTiming().Begin(cmd, GpuCategory::kPresent, "present");
  }
  VkImageMemoryBarrier to_general{};
  to_general.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_general.srcAccessMask =
      context.image_ever_written_previously()
          ? rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask
          : 0;
  to_general.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  to_general.oldLayout = context.image_ever_written_previously()
                             ? rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalLayout
                             : VK_IMAGE_LAYOUT_UNDEFINED;
  to_general.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_general.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_general.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_general.image = context.image();
  to_general.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  const VkPipelineStageFlags acquire_src_stage =
      context.image_ever_written_previously()
          ? VkPipelineStageFlags(rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask)
          : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  dfn.vkCmdPipelineBarrier(cmd, acquire_src_stage | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                           &to_general);

  dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, present_pipeline_);
  dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, present_pipeline_layout_, 0, 1,
                              &set, 0, nullptr);
  PresentPushConstants pc{};
  std::memcpy(pc.fallback_color, kFallbackClearColor, sizeof(kFallbackClearColor));
  pc.extent[0] = width;
  pc.extent[1] = height;
  pc.src_extent[0] = has_source ? frontbuffer->width : 0u;
  pc.src_extent[1] = has_source ? frontbuffer->height : 0u;
  dfn.vkCmdPushConstants(cmd, present_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc),
                         &pc);
  dfn.vkCmdDispatch(cmd, (width + 15u) / 16u, (height + 7u) / 8u, 1u);

  VkImageMemoryBarrier to_present = to_general;
  to_present.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  to_present.dstAccessMask = rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask;
  to_present.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_present.newLayout = rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalLayout;
  dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           rex::ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask, 0, 0,
                           nullptr, 0, nullptr, 1, &to_present);
  if (gpu_timing) {
    GpuTiming().End(cmd);
  }

  if (!SubmitLocked()) {
    return false;
  }
  if (has_source) {
    ++stats_.presents_frontbuffer;
  } else {
    ++stats_.presents_fallback;
  }
  context.SetIs8bpc(true);
  return true;
}

void NativeRenderer::Swap(uint8_t* base, uint32_t dev, uint32_t frontbuffer) {
  const uint64_t swap_enter_ns = perf_on_ ? PerfNowNs() : 0;
  AwaitPendingAsyncResources();

  rex::system::X_VIDEO_MODE video_mode{};
  rex::kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
  const uint32_t display_w = std::max(uint32_t(video_mode.display_width), 1280u);
  const uint32_t display_h = std::max(uint32_t(video_mode.display_height), 720u);

  uint32_t fb_w = display_w;
  uint32_t fb_h = display_h;
  rex::graphics::xenos::xe_gpu_texture_fetch_t fb_fetch{};
  bool has_fb_fetch = false;
  if (base && IsPlausibleGuestAddr(frontbuffer)) {
    // GPUTEXTURE_FETCH_CONSTANT lives at pTexture + 28; dword_2 (+36) packs width-1 / height-1.
    const uint32_t d2 = LoadGuestU32(base, frontbuffer + 36u);
    const uint32_t w = (d2 & 0x1FFFu) + 1u;
    const uint32_t h = ((d2 >> 13) & 0x1FFFu) + 1u;
    if (w >= 64u && w <= 4096u && h >= 64u && h <= 4096u) {
      fb_w = w;
      fb_h = h;
    }
    fb_fetch = TextureManager::ReadFetchConstantFromD3DTexture(base, frontbuffer);
    has_fb_fetch = true;
  }

  std::lock_guard lock(gpu_mutex_);
  aniso_override_ = REXCVAR_GET(ssx_native_anisotropic_override);
  dev = ResolveDeviceAddr(base, dev);
  const uint32_t swap_fence = current_fence_++;
  last_inserted_fence_ = swap_fence;
  const uint64_t pre_swap_sub =
      submission_tracker_ ? submission_tracker_->GetCurrentSubmission() : 0;

  if (initialized_ && presenter_) {
    TextureHandle fb_handle{};
    bool fb_valid = false;
    if (has_fb_fetch && texture_manager_ && texture_manager_->IsGpuResident(fb_fetch) &&
        BeginCommandsLocked()) {
      fb_handle = texture_manager_->ResolveFetchConstant(fb_fetch, slots_[current_slot_].cmd,
                                                         open_submission_);
      fb_valid = fb_handle.is_valid;
    }
    const uint32_t scaled_fb_w = fb_valid ? fb_handle.width : fb_w * render_scale_;
    const uint32_t scaled_fb_h = fb_valid ? fb_handle.height : fb_h * render_scale_;
    const uint32_t present_w = present_override_w_ ? present_override_w_ : scaled_fb_w;
    const uint32_t present_h = present_override_h_ ? present_override_h_ : scaled_fb_h;
    presenter_->RefreshGuestOutput(
        present_w, present_h, display_w, display_h,
        [this, present_w, present_h, fb_valid, &fb_handle](
            rex::ui::Presenter::GuestOutputRefreshContext& context) {
          auto& vk_ctx = static_cast<
              rex::ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext&>(context);
          return PresentLocked(vk_ctx, present_w, present_h, fb_valid ? &fb_handle : nullptr);
        });
  }
  // Submit anything still open (e.g. RefreshGuestOutput skipped the refresher).
  if (cmd_open_) {
    SubmitLocked();
  }

  if (submission_tracker_) {
    const uint64_t post_swap_sub = submission_tracker_->GetCurrentSubmission();
    if (post_swap_sub > pre_swap_sub) {
      pending_fences_.emplace_back(swap_fence, post_swap_sub - 1);
    } else if (SubmitEmptyFenceSignalLocked()) {
      pending_fences_.emplace_back(swap_fence, pre_swap_sub);
    } else {
      retired_fence_ = swap_fence;
    }
  } else {
    retired_fence_ = swap_fence;
  }

  RefreshCompletedFencesLocked(base, dev);
  if (base && IsPlausibleGuestAddr(dev)) {
    StoreGuestU32(base, dev + 15344u, swap_fence);
  }
  if (texture_manager_) {
    texture_manager_->BeginFrame();
  }
  if (frame_draws_) {
    ++frame_index_;
  }
  if (log_start_frame_ == UINT64_MAX) {
    const int32_t log_start_seconds = REXCVAR_GET(ssx_native_draw_log_start_seconds);
    const auto now = std::chrono::steady_clock::now();
    if (!log_clock_started_) {
      log_clock_start_ = now;
      log_clock_started_ = true;
    }
    if (log_start_seconds <= 0) {
      log_start_frame_ = 0;
    } else if (now - log_clock_start_ >= std::chrono::seconds(log_start_seconds)) {
      log_start_frame_ = frame_index_;
      if (REXCVAR_GET(ssx_native_draw_log_frames) > 0) {
        REXLOG_INFO("NativeRenderer: draw log window starts at frame {}", frame_index_);
      }
    }
  }
  {
    // Swap-to-swap frame time and per-frame shader / pipeline creation (hitch log).
    const uint64_t now_ns = PerfNowNs();
    if (perf_last_swap_ns_ != 0) {
      const uint64_t frame_ns = now_ns - perf_last_swap_ns_;
      perf_worst_frame_ns_ = std::max(perf_worst_frame_ns_, frame_ns);
      run_worst_frame_ns_ = std::max(run_worst_frame_ns_, frame_ns);
      if (frame_ns > 20000000ull) {
        ++perf_slow_frames_;
        ++run_slow_frames_;
      }
      const GuestCreationSnapshot c = GuestCreationSnapshot::Take();
      const GuestCreationSnapshot d = c - frame_last_creation_;
      frame_last_creation_ = c;
      if (frame_ns > 50000000ull && d.total_ns() != 0) {
        ++run_hitch_frames_;
        REXLOG_INFO(
            "NativeRenderer hitch: frame {} took {:.1f} ms, creation {:.1f} ms (translations={} "
            "{:.1f} ms, modules={} {:.1f} ms, pipelines={} {:.1f} ms)",
            swap_count_.load(std::memory_order_relaxed), double(frame_ns) * 1e-6,
            double(d.total_ns()) * 1e-6, d.translations, double(d.translate_ns) * 1e-6,
            d.modules, double(d.module_ns) * 1e-6, d.pipelines, double(d.pipeline_ns) * 1e-6);
      }
    } else {
      frame_last_creation_ = GuestCreationSnapshot::Take();
    }
    perf_last_swap_ns_ = now_ns;
  }
  frame_draws_ = 0;
  // --ssx_native_gpu_timing reports once per second independently of
  // --ssx_native_perf_stats. Averages are over collected submissions, so the
  // few frames still in flight in other slots do not skew the result.
  if (GpuTiming().enabled()) {
    const uint64_t gpu_now_ns = PerfNowNs();
    if (gpu_report_start_ns_ == 0) {
      gpu_report_start_ns_ = gpu_now_ns;
    } else if (gpu_now_ns - gpu_report_start_ns_ >= 1000000000ull) {
      std::string gpu_line;
      std::string top_passes_line;
      if (GpuTiming().TakeReport(gpu_line, top_passes_line)) {
        REXLOG_INFO("{}", gpu_line);
        if (!top_passes_line.empty()) {
          REXLOG_INFO("{}", top_passes_line);
        }
      }
      gpu_report_start_ns_ = gpu_now_ns;
    }
  }
  if (perf_on_) {
    perf_.stage_ns[size_t(PerfStage::kSwap)].fetch_add(PerfNowNs() - swap_enter_ns,
                                                       std::memory_order_relaxed);
    ++perf_.frames;
    PerfReportLocked();
  }
  const uint64_t swaps = swap_count_.fetch_add(1, std::memory_order_relaxed) + 1;
  if ((swaps % 600u) == 0u) {
    REXLOG_INFO(
        "NativeRenderer: swaps={} draws={} (ok={} no_shader={} no_raster={} no_effect={} "
        "unsupported_prim={} "
        "failed={} oos={}) clears={} resolves={} (failed={}) submissions={} present(fb={} "
        "fallback={}) pipelines={} rts={} ring_hw={} KiB",
        swaps, stats_.draws_total, stats_.draws_done, stats_.draws_no_shader,
        stats_.draws_no_rasterization, stats_.draws_no_effect, stats_.draws_unsupported_prim, stats_.draws_failed,
        stats_.draws_out_of_space, stats_.clears, stats_.resolves, stats_.resolves_failed,
        stats_.submissions, stats_.presents_frontbuffer, stats_.presents_fallback,
        pipeline_cache_ ? pipeline_cache_->pipeline_count() : 0,
        render_target_manager_ ? render_target_manager_->count() : 0,
        buffer_manager_ ? (buffer_manager_->high_watermark() >> 10) : 0);
  }
}

void NativeRenderer::OnCreateShaderForTest(bool is_pixel, uint8_t* base, uint32_t func_addr) {
  ShaderManager::Get().OnCreateShaderForTest(is_pixel, base, func_addr);
}

ShaderTestSnapshot NativeRenderer::GetShaderTestSnapshot() const {
  return ShaderManager::Get().GetShaderTestSnapshot();
}

static const char* HostTopologyName(uint32_t topology) {
  switch (VkPrimitiveTopology(topology)) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
      return "point_list";
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
      return "line_list";
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
      return "line_strip";
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
      return "triangle_list";
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
      return "triangle_strip";
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
      return "triangle_fan";
    default:
      return "other";
  }
}

void NativeRenderer::PerfReportLocked() {
  const uint64_t now = PerfNowNs();
  const uint64_t window_ns = now - perf_window_start_ns_;
  if (window_ns < 1000000000ull) {
    return;
  }
  std::array<uint64_t, size_t(PerfStage::kCount)> ns{};
  for (size_t i = 0; i < ns.size(); ++i) {
    ns[i] = perf_.stage_ns[i].exchange(0, std::memory_order_relaxed) + perf_.draw_stage_ns[i];
    perf_.draw_stage_ns[i] = 0;
  }
  const double secs = double(window_ns) * 1e-9;
  const double frames = double(std::max<uint64_t>(perf_.frames, 1));
  const double draws = double(std::max<uint64_t>(perf_.draw_calls, 1));
  auto ms_per_frame = [&](uint64_t v) { return double(v) * 1e-6 / frames; };
  auto us_per_draw = [&](PerfStage st) { return double(ns[size_t(st)]) * 1e-3 / draws; };
  uint64_t draw_stage_sum = 0;
  for (size_t i = 0; i < size_t(PerfStage::kDrawOther); ++i) {
    draw_stage_sum += ns[i];
  }
  // Draw hook time not charged to a named stage (early outs, rasterization checks,
  // BeginCommandsLocked slot waits, out-of-space resubmission, bookkeeping).
  const uint64_t other_ns =
      perf_.draw_hook_ns > draw_stage_sum ? perf_.draw_hook_ns - draw_stage_sum : 0;
  const uint64_t hooks_ns = perf_.draw_hook_ns + ns[size_t(PerfStage::kClear)] +
                            ns[size_t(PerfStage::kResolve)] + ns[size_t(PerfStage::kSwap)] +
                            ns[size_t(PerfStage::kFenceWait)] +
                            ns[size_t(PerfStage::kFenceQuery)];
  const uint64_t submissions = stats_.submissions - perf_last_submissions_;
  const uint64_t ring_bytes =
      buffer_manager_ ? buffer_manager_->bytes_uploaded_total() - perf_last_ring_bytes_ : 0;
  const uint64_t dedup_hits =
      buffer_manager_ ? buffer_manager_->dedup_hits_total() - perf_last_dedup_hits_ : 0;
  REXLOG_INFO(
      "NativeRenderer perf: fps={:.1f} draws/f={:.0f} (done {:.0f}) clears/f={:.1f} "
      "resolves/f={:.1f} subs/f={:.2f} (fence_q {:.2f}, oos {:.2f}) passes/f={:.1f} "
      "tex/draw={:.2f} vtx={:.0f} KiB/f (dedup hits/f {:.1f}) idx={:.0f} KiB/f const={:.0f} KiB/f",
      double(perf_.frames) / secs, double(perf_.draw_calls) / frames,
      double(perf_.draws_done) / frames, double(perf_.clear_calls) / frames,
      double(perf_.resolve_calls) / frames, double(submissions) / frames,
      double(perf_.fence_query_submits) / frames, double(perf_.oos_submits) / frames,
      double(perf_.render_passes) / frames, double(perf_.texture_bindings) / draws,
      double(ring_bytes) / 1024.0 / frames, double(dedup_hits) / frames,
      double(perf_.index_bytes) / 1024.0 / frames, double(perf_.constant_bytes) / 1024.0 / frames);
  REXLOG_INFO(
      "NativeRenderer perf: frame={:.2f} ms hooks={:.2f} ms ({:.0f}%): draws={:.2f} ms "
      "({:.2f} us/draw) clear={:.2f} resolve={:.2f} swap={:.2f} fence_wait={:.2f} "
      "fence_query={:.2f}",
      1000.0 * secs / frames, ms_per_frame(hooks_ns),
      100.0 * double(hooks_ns) / double(window_ns), ms_per_frame(perf_.draw_hook_ns),
      double(perf_.draw_hook_ns) * 1e-3 / draws, ms_per_frame(ns[size_t(PerfStage::kClear)]),
      ms_per_frame(ns[size_t(PerfStage::kResolve)]), ms_per_frame(ns[size_t(PerfStage::kSwap)]),
      ms_per_frame(ns[size_t(PerfStage::kFenceWait)]),
      ms_per_frame(ns[size_t(PerfStage::kFenceQuery)]));
  {
    std::string ends;
    for (size_t i = 0; i < size_t(PassEnd::kCount); ++i) {
      ends += fmt::format(" {}={:.1f}", kPassEndNames[i], double(perf_.pass_ends[i]) / frames);
    }
    REXLOG_INFO(
        "NativeRenderer perf: passes/f={:.1f} empty={:.1f} ends/f:{} | merge={} merged_draws/f={:.1f} "
        "no_effect_draws/f={:.1f} "
        "clears/f: in_pass={:.1f} deferred={:.1f} folded={:.1f} load_op_clear={:.1f}",
        double(perf_.render_passes) / frames, double(perf_.empty_passes) / frames, ends,
        pass_merge_ ? "on" : "off", double(perf_.merged_draws) / frames,
        double(perf_.no_effect_draws) / frames,
        double(perf_.inpass_clears) / frames, double(perf_.deferred_clears) / frames,
        double(perf_.folded_clears) / frames, double(perf_.load_op_clears) / frames);
    perf_.pass_ends.fill(0);
    perf_.empty_passes = perf_.merged_draws = perf_.no_effect_draws = perf_.inpass_clears = perf_.deferred_clears =
        perf_.folded_clears = perf_.load_op_clears = 0;
  }
  std::string stages;
  for (size_t i = 0; i < size_t(PerfStage::kDrawOther); ++i) {
    stages += fmt::format("{}={:.2f} ", kPerfStageNames[i], us_per_draw(PerfStage(i)));
  }
  stages += fmt::format("other={:.2f}", double(other_ns) * 1e-3 / draws);
  REXLOG_INFO("NativeRenderer perf: us/draw {}", stages);
  const uint64_t write_gen = buffer_manager_ ? buffer_manager_->write_generation() : 0;
  const uint64_t vb_hits = buffer_manager_ ? buffer_manager_->static_vb_hits() : 0;
  const uint64_t vb_lookups = buffer_manager_ ? buffer_manager_->static_vb_lookups() : 0;
  const uint64_t ib_hits = buffer_manager_ ? buffer_manager_->static_ib_hits() : 0;
  const uint64_t ib_lookups = buffer_manager_ ? buffer_manager_->static_ib_lookups() : 0;
  const uint64_t vb_d_hits = vb_hits - perf_last_vb_hits_;
  const uint64_t vb_d_lookups = vb_lookups - perf_last_vb_lookups_;
  const uint64_t ib_d_hits = ib_hits - perf_last_ib_hits_;
  const uint64_t ib_d_lookups = ib_lookups - perf_last_ib_lookups_;
  REXLOG_INFO(
      "NativeRenderer perf: vertex streams/f={:.0f} (range-limited {:.0f}%) whole-buffer "
      "equivalent={:.0f} KiB/f, VB/IB/texture locks/f={:.1f} static_hit(vb={:.0f}%, ib={:.0f}%)",
      double(perf_.vertex_streams) / frames,
      perf_.vertex_streams ? 100.0 * double(perf_.vertex_range_streams) /
                                 double(perf_.vertex_streams)
                           : 0.0,
      double(perf_.vertex_full_bytes) / 1024.0 / frames,
      double(write_gen - perf_last_write_gen_) / frames,
      vb_d_lookups ? 100.0 * double(vb_d_hits) / double(vb_d_lookups) : 0.0,
      ib_d_lookups ? 100.0 * double(ib_d_hits) / double(ib_d_lookups) : 0.0);
  perf_last_write_gen_ = write_gen;
  perf_last_vb_hits_ = vb_hits;
  perf_last_vb_lookups_ = vb_lookups;
  perf_last_ib_hits_ = ib_hits;
  perf_last_ib_lookups_ = ib_lookups;
  perf_.vertex_streams = perf_.vertex_range_streams = perf_.vertex_full_bytes = 0;

  const GuestCreationSnapshot creation = GuestCreationSnapshot::Take();
  const GuestCreationSnapshot cd = creation - perf_last_creation_;
  perf_last_creation_ = creation;
  REXLOG_INFO(
      "NativeRenderer perf: create translate={} ({:.2f} ms) modules={} ({:.2f} ms) "
      "pipelines={} ({:.2f} ms) prewarm_hits(shaders={} pipelines={}) worst_frame={:.2f} ms "
      "frames>20ms={}",
      cd.translations, double(cd.translate_ns) * 1e-6, cd.modules, double(cd.module_ns) * 1e-6,
      cd.pipelines, double(cd.pipeline_ns) * 1e-6, cd.prewarm_shader_hits,
      cd.prewarm_pipeline_hits, double(perf_worst_frame_ns_) * 1e-6, perf_slow_frames_);
  perf_worst_frame_ns_ = 0;
  perf_slow_frames_ = 0;

  perf_.draw_hook_ns = 0;
  perf_.draw_calls = 0;
  perf_.draws_done = 0;
  perf_.clear_calls = 0;
  perf_.resolve_calls = 0;
  perf_.texture_bindings = 0;
  perf_.vertex_bytes = 0;
  perf_.index_bytes = 0;
  perf_.constant_bytes = 0;
  perf_.fence_query_submits = 0;
  perf_.oos_submits = 0;
  perf_.render_passes = 0;
  perf_.frames = 0;
  perf_last_submissions_ = stats_.submissions;
  perf_last_ring_bytes_ = buffer_manager_ ? buffer_manager_->bytes_uploaded_total() : 0;
  perf_last_dedup_hits_ = buffer_manager_ ? buffer_manager_->dedup_hits_total() : 0;
  perf_window_start_ns_ = now;
}

void NativeRenderer::LogSummary() const {
  const auto* gs = NativeGraphicsSystem::Instance();
  const uint64_t wptr_writes = gs ? gs->post_init_wptr_writes() : 0;
  const uint64_t vblanks = gs ? gs->vblank_count() : 0;

  {
    std::lock_guard lock(diag_mutex_);
    REXLOG_INFO(
        "NativeRenderer summary: swaps={}, vblanks={}, dead_path_hits={}, "
        "post_init_cp_rb_wptr_writes={}, distinct_SetPredication_r4={}",
        swap_count_.load(std::memory_order_relaxed), vblanks,
        dead_path_hits_.load(std::memory_order_relaxed), wptr_writes,
        predication_r4_counts_.size());
    for (const auto& [val, count] : predication_r4_counts_) {
      REXLOG_INFO("  SetPredication r4=0x{:08X}: {} calls", val, count);
    }
    std::vector<std::pair<uint64_t, uint64_t>> lr_counts(predication_r4_lr_counts_.begin(),
                                                         predication_r4_lr_counts_.end());
    std::sort(lr_counts.begin(), lr_counts.end(),
              [](const auto& a, const auto& b) {
                return a.second != b.second ? a.second > b.second : a.first < b.first;
              });
    for (const auto& [key, count] : lr_counts) {
      REXLOG_INFO("  SetPredication r4=0x{:08X} LR=0x{:08X}: {} calls",
                  uint32_t(uint64_t(key) >> 32), uint32_t(key), count);
    }
  }
  {
    std::lock_guard lock(gpu_mutex_);
    REXLOG_INFO(
        "NativeRenderer draw summary: draws={} ok={} no_shader={} no_raster={} no_effect={} "
        "unsupported_prim={} failed={} out_of_space={} clears={} resolves={} (failed={}) "
        "submissions={} present_fb={} present_fallback={} inline_const_syncs(vs={}, ps={})",
        stats_.draws_total, stats_.draws_done, stats_.draws_no_shader,
        stats_.draws_no_rasterization, stats_.draws_no_effect, stats_.draws_unsupported_prim,
        stats_.draws_failed, stats_.draws_out_of_space, stats_.clears, stats_.resolves, stats_.resolves_failed,
        stats_.submissions, stats_.presents_frontbuffer, stats_.presents_fallback,
        inline_vs_const_syncs_.load(std::memory_order_relaxed),
        inline_ps_const_syncs_.load(std::memory_order_relaxed));
    for (size_t i = 0; i < stats_.prim_counts.size(); ++i) {
      if (stats_.prim_counts[i]) {
        REXLOG_INFO("  prim type {}: {} draws", i, stats_.prim_counts[i]);
      }
    }
    for (size_t i = 0; i < stats_.host_topology_counts.size(); ++i) {
      if (stats_.host_topology_counts[i]) {
        REXLOG_INFO("  host topology {}: {} draws", HostTopologyName(uint32_t(i)),
                    stats_.host_topology_counts[i]);
      }
    }
    REXLOG_INFO("  primitive restart: enabled_draws={} reset_index_seen_draws={}",
                stats_.restart_draws, stats_.reset_index_seen_draws);
    if (buffer_manager_) {
      REXLOG_INFO(
          "  ring: uploaded={} MiB dedup_hits={} high_watermark={} KiB, static_vb={}/{} (ups={}), "
          "static_ib={}/{} (ups={})",
          buffer_manager_->bytes_uploaded_total() >> 20, buffer_manager_->dedup_hits_total(),
          buffer_manager_->high_watermark() >> 10, buffer_manager_->static_vb_hits(),
          buffer_manager_->static_vb_lookups(), buffer_manager_->static_vb_uploads(),
          buffer_manager_->static_ib_hits(), buffer_manager_->static_ib_lookups(),
          buffer_manager_->static_ib_uploads());
    }
    if (pipeline_cache_) {
      REXLOG_INFO("  pipelines={} pipeline_failures={}", pipeline_cache_->pipeline_count(),
                  pipeline_cache_->pipeline_failures());
    }
    if (render_target_manager_) {
      render_target_manager_->LogSummary();
    }
    if (texture_manager_) {
      texture_manager_->LogResolveSummary();
    }
    if (render_target_manager_) {
      render_target_manager_->LogAliasSummary();
    }
  }

  const ShaderTestSnapshot st = GetShaderTestSnapshot();
  if (st.enabled || st.vs_calls > 0 || st.ps_calls > 0) {
    REXLOG_INFO(
        "NativeRenderer shader test summary (spirv_tools={}): VS calls={} distinct(ok={}, "
        "failed={}), PS calls={} distinct(ok={}, failed={}), bad_headers={}, "
        "invalid_ucode={}, no_program_descriptor={}, literal_prefixed_programs={}",
        st.spirv_tools_active, st.vs_calls, st.vs_translated_ok, st.vs_failed, st.ps_calls,
        st.ps_translated_ok, st.ps_failed, st.bad_headers, st.invalid_ucode, st.bad_descriptors,
        st.literal_prefixed);
    for (const auto& f : st.failures) {
      REXLOG_WARN("  shader test failure [{} hash=0x{:016X} bytes={}]: {}",
                  f.is_pixel ? "PS" : "VS", f.ucode_hash, f.ucode_bytes, f.reason);
    }
  }
  if (texture_manager_) {
    texture_manager_->LogSummary();
  }
}

void NativeRenderer::AttachMemoryLocked(rex::memory::Memory* memory) {
  memory_ = memory;
  if (memory_) {
    write_watcher_.Attach(memory_);
  } else {
    write_watcher_.Detach();
  }
  if (texture_manager_) {
    texture_manager_->SetMemory(memory_, memory_ ? &write_watcher_ : nullptr);
  }
  if (buffer_manager_) {
    buffer_manager_->SetWriteWatcher(memory_ ? &write_watcher_ : nullptr);
  }
}

void NativeRenderer::SetMemory(rex::memory::Memory* memory) {
  std::lock_guard lock(gpu_mutex_);
  AttachMemoryLocked(memory);
}

void NativeRenderer::OnDrawForTextureDump(uint8_t* base, uint32_t dev) {
  std::lock_guard lock(gpu_mutex_);
  if (!initialized_ || !texture_manager_) {
    return;
  }
  if (!memory_) {
    if (auto* gs = NativeGraphicsSystem::Instance()) {
      AttachMemoryLocked(gs->memory());
    }
  }
  // The dump path uses internal submissions; flush ours first to keep ordering.
  if (cmd_open_) {
    SubmitLocked();
  }
  texture_manager_->InspectAndDumpBoundTextures(base, ResolveDeviceAddr(base, dev));
}

}  // namespace ssx::native
