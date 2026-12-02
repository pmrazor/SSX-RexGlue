// ssx - Native renderer guest-thread cost accounting (--ssx_native_perf_stats).
//
// Stage times are relaxed atomics (PerfScope destructors of hooks that take
// gpu_mutex_ run after the lock is released); the other counters are only
// touched with gpu_mutex_ held. When the cvar is off every helper reduces to a
// branch on a cached bool.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace ssx::native {

enum class PerfStage : uint32_t {
  // Draw hooks (DrawIndexed / DrawAuto / DrawUP).
  kMutexWait,
  kConstSync,       // SyncDirtyFloatConstants (inline SetShaderConstantF dirty blocks)
  kStateDecode,     // StateDecoder::Load + SetDrawRegisters
  kShaderResolve,   // ShaderManager::ResolveDrawShaders
  kRenderTargets,   // GetBoundRenderTargetsLocked (RT lookup / creation)
  kTextures,        // TextureManager::ResolveFetchConstant per binding (+ uploads)
  kSamplers,        // BuildSamplerKey + PipelineCache::GetSampler
  kDescriptors,     // pipeline layout lookup, descriptor set allocation + update
  kVertexUpload,    // vertex fetch ranges copied into the ring
  kIndexConvert,    // index swap / expansion into the ring
  kConstantPack,    // float constant bank packing + system constants
  kConstantUpload,  // UBO de-dup / ring copies
  kPipeline,        // shader modules + PipelineCache::GetPipeline
  kBeginRendering,  // BeginRenderingLocked (PrepareForRender, EDRAM tiles, transfers)
  kRecord,          // vkCmd* recording
  kDrawOther,       // early-out paths, out-of-space resubmission, bookkeeping
  // Other hooks.
  kClear,
  kResolve,
  kSwap,
  kFenceWait,   // BlockOnFence / BlockUntilIdle
  kFenceQuery,  // IsFencePending / InsertFence / GetCurrentFence
  kCount,
};

inline constexpr std::array<const char*, size_t(PerfStage::kCount)> kPerfStageNames = {
    "mutex",  "const_sync", "decode", "shader",   "rt",       "tex",     "samp",
    "desc",   "vtx",        "idx",    "cpack",    "cupload",  "pipe",    "begin_rt",
    "record", "other",      "clear",  "resolve",  "swap",     "fence_w", "fence_q",
};

inline uint64_t PerfNowNs() noexcept {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

struct PerfCounters {
  std::array<std::atomic<uint64_t>, size_t(PerfStage::kCount)> stage_ns{};
  // Non-atomic stages accumulated strictly on the guest render thread under gpu_mutex_.
  std::array<uint64_t, size_t(PerfStage::kCount)> draw_stage_ns{};
  uint64_t draw_hook_ns = 0;  // wall time inside draw hooks (incl. mutex wait)
  uint64_t draw_calls = 0;
  uint64_t draws_done = 0;
  uint64_t clear_calls = 0;
  uint64_t resolve_calls = 0;
  uint64_t texture_bindings = 0;
  uint64_t vertex_bytes = 0;
  uint64_t index_bytes = 0;
  uint64_t constant_bytes = 0;
  uint64_t fence_query_submits = 0;  // IsFencePending flushing an open batch
  uint64_t oos_submits = 0;          // ring / descriptor pool full during a draw
  uint64_t render_passes = 0;
  uint64_t frames = 0;
  uint64_t vertex_streams = 0;        // vertex fetch constants uploaded
  uint64_t vertex_range_streams = 0;  // ... of which only the referenced index range
  uint64_t vertex_full_bytes = 0;     // bytes a whole-buffer copy would have taken
};

// Sequential stage timer: Mark(stage) charges the time since the previous mark.
class PerfLap {
 public:
  PerfLap(bool enabled, PerfCounters& counters) noexcept
      : counters_(counters), last_(enabled ? PerfNowNs() : 0), enabled_(enabled) {}
  void Mark(PerfStage stage) noexcept {
    if (enabled_) {
      const uint64_t now = PerfNowNs();
      counters_.draw_stage_ns[size_t(stage)] += (now - last_);
      last_ = now;
    }
  }
  bool enabled() const noexcept { return enabled_; }

 private:
  PerfCounters& counters_;
  uint64_t last_;
  bool enabled_;
};

// Charges the whole scope (including any gpu_mutex_ wait inside it) to a stage.
class PerfScope {
 public:
  PerfScope(bool enabled, PerfCounters& counters, PerfStage stage) noexcept
      : counters_(enabled ? &counters : nullptr), stage_(stage), t0_(enabled ? PerfNowNs() : 0) {}
  ~PerfScope() {
    if (counters_) {
      counters_->stage_ns[size_t(stage_)].fetch_add(PerfNowNs() - t0_, std::memory_order_relaxed);
    }
  }
  PerfScope(const PerfScope&) = delete;
  PerfScope& operator=(const PerfScope&) = delete;

 private:
  PerfCounters* counters_;
  PerfStage stage_;
  uint64_t t0_;
};

}  // namespace ssx::native
