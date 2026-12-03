// ssx - Native renderer persistent shader / pipeline cache and startup pre-warm
// (--ssx_native_shader_cache, --ssx_native_shader_cache_dir).
//
// Two files under the cache directory:
//   shaders.bin    - what the draw path translated and which pipelines it created: guest
//                    microcode (post host vfetch / interpolator patching) keyed by
//                    (stage, resolution scale, ucode hash) with the SpirvShaderTranslator
//                    modification values used, plus StablePipelineKeys (SPIR-V hashes,
//                    layout binding counts, fixed-function state). No SPIR-V or driver data,
//                    so it stays valid across GPUs; the header carries a format version and
//                    the SDK version string, and the payload an XXH3 checksum.
//   pipelines.vkc  - VkPipelineCache data behind a header with the device's vendorID /
//                    deviceID / driverVersion / pipelineCacheUUID and an XXH3 checksum;
//                    discarded on any mismatch.
//
// Start() (from InitializeShaderStorage, before the guest's main thread runs) loads both
// files, seeds the VkPipelineCache and starts worker threads that re-translate the recorded
// shaders with their own translators (handing results to ShaderManager under its mutex) and
// then create the recorded pipelines into PipelineCache's pre-warm map, which the draw path
// adopts on its first miss. Nothing on the draw path waits for the workers: a draw that
// arrives first translates / creates synchronously as before.
// Files are written atomically (temp + rename) every 30 s when there are new records and at
// Stop().

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/device.h>

#include "native_renderer/pipeline_cache.h"

REXCVAR_DECLARE(bool, ssx_native_shader_cache);
REXCVAR_DECLARE(std::string, ssx_native_shader_cache_dir);

namespace ssx::native {

class ShaderStorage {
 public:
  static ShaderStorage& Get();

  // Loads the cache from `dir` and starts the pre-warm workers. Call with the renderer's
  // gpu_mutex_ held and before the first guest draw (the VkPipelineCache is replaced).
  void Start(const std::filesystem::path& dir, const rex::ui::vulkan::VulkanDevice* device,
             PipelineCache* pipeline_cache, uint32_t scale);
  // Stops the workers and writes the cache. Call before ShaderManager / PipelineCache
  // shut down.
  void Stop();

  bool active() const noexcept { return active_.load(std::memory_order_acquire); }

  // Draw path (ShaderManager mutex / gpu_mutex_ held); no-ops unless active.
  void RecordShader(rex::graphics::xenos::ShaderType type, uint32_t scale_x, uint32_t scale_y,
                    uint64_t ucode_hash, std::span<const uint32_t> ucode, uint64_t modification,
                    uint64_t spirv_hash);
  void RecordPipeline(const StablePipelineKey& key);

 private:
  ShaderStorage() = default;

  struct ShaderRecordKey {
    uint64_t ucode_hash = 0;
    uint8_t type = 0;
    uint8_t scale_x = 1;
    uint8_t scale_y = 1;
    bool operator==(const ShaderRecordKey&) const noexcept = default;
  };
  struct ShaderRecordKeyHash {
    size_t operator()(const ShaderRecordKey& k) const noexcept {
      return size_t(k.ucode_hash ^ (uint64_t(k.type) << 56) ^ (uint64_t(k.scale_x) << 48) ^
                    (uint64_t(k.scale_y) << 40));
    }
  };
  struct ShaderRecord {
    std::vector<uint32_t> ucode;
    std::vector<uint64_t> mods;  // unique, in first-use order
  };
  struct PipelineRecord {
    StablePipelineKey key;
    uint8_t scale = 0;  // resolution scale of the VS translation (0 = unknown)
  };

  bool LoadRecordsLocked(const std::filesystem::path& path);
  std::vector<uint8_t> SerializeRecordsLocked() const;
  std::vector<uint8_t> LoadVkPipelineCacheFile(const std::filesystem::path& path) const;
  void Save();
  void PrewarmMain();
  void SaverMain();

  std::mutex mutex_;  // records, spirv_scale_, dirty_
  std::atomic<bool> active_{false};
  std::atomic<bool> stop_{false};
  std::filesystem::path dir_;
  const rex::ui::vulkan::VulkanDevice* device_ = nullptr;
  PipelineCache* pipeline_cache_ = nullptr;
  uint32_t scale_ = 1;
  VkPhysicalDeviceProperties device_props_{};

  std::unordered_map<ShaderRecordKey, ShaderRecord, ShaderRecordKeyHash> shaders_;
  std::vector<ShaderRecordKey> shader_order_;
  std::unordered_map<StablePipelineKey, uint8_t, StablePipelineKey::Hasher> pipelines_;
  std::vector<StablePipelineKey> pipeline_order_;
  // SPIR-V hash -> resolution scale it was translated at (tags pipeline records).
  std::unordered_map<uint64_t, uint8_t> spirv_scale_;
  bool dirty_ = false;
  uint64_t loaded_shaders_ = 0;
  uint64_t loaded_mods_ = 0;
  uint64_t loaded_pipelines_ = 0;

  std::thread prewarm_thread_;
  std::thread saver_thread_;
  std::mutex saver_mutex_;
  std::condition_variable saver_cv_;
  std::mutex save_io_mutex_;
};

}  // namespace ssx::native
