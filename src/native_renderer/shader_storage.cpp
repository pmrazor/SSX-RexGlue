// ssx - Native renderer persistent shader / pipeline cache and startup pre-warm.
// See shader_storage.h for the file format and threading.

#include "native_renderer/shader_storage.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <string_view>
#include <system_error>

#include <xxh3.h>

#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/logging.h>
#include <rex/string/buffer.h>
#include <rex/ui/vulkan/util.h>
#include <rex/version.h>

#include "native_renderer/perf_stats.h"
#include "native_renderer/shader_manager.h"

REXCVAR_DEFINE_BOOL(ssx_native_shader_cache, true, "SSX",
                    "Native renderer: persistent shader / pipeline cache. Records the shader "
                    "translations and pipelines the game used, re-creates them on worker "
                    "threads at the next startup and keeps a VkPipelineCache on disk.")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(ssx_native_shader_cache_dir, "", "SSX",
                      "Native renderer: directory of the persistent shader cache (empty = "
                      "<cache_root>/native_vulkan, i.e. Documents/ssx/cache/native_vulkan on "
                      "Windows by default).")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace ssx::native {

namespace {

using rex::graphics::SpirvShader;
using rex::graphics::SpirvShaderTranslator;
namespace xenos = rex::graphics::xenos;

constexpr char kRecordsFile[] = "shaders.bin";
constexpr char kVkCacheFile[] = "pipelines.vkc";
constexpr char kRecordsMagic[8] = {'S', 'S', 'X', 'N', 'S', 'H', 'C', '1'};
constexpr char kVkCacheMagic[8] = {'S', 'S', 'X', 'N', 'V', 'K', 'C', '1'};
// Bump when the record layout, the meaning of the recorded keys (PipelineKey state bits,
// modification synthesis) or the host ucode patching changes.
constexpr uint32_t kFormatVersion = 1;
constexpr uint32_t kMaxUcodeWords = 1u << 16;
constexpr uint32_t kMaxModsPerShader = 4096;
constexpr uint32_t kMaxRecords = 1u << 20;
constexpr auto kSaveInterval = std::chrono::seconds(30);

struct RecordsHeader {
  char magic[8];
  uint32_t format_version;
  uint32_t header_size;
  uint64_t build_key;
  uint32_t shader_count;
  uint32_t pipeline_count;
  uint64_t payload_size;
  uint64_t payload_hash;
};
static_assert(sizeof(RecordsHeader) == 48);

struct ShaderRecordHeader {
  uint8_t type;
  uint8_t scale_x;
  uint8_t scale_y;
  uint8_t pad0;
  uint32_t word_count;
  uint32_t mod_count;
  uint32_t pad1;
  uint64_t ucode_hash;
};
static_assert(sizeof(ShaderRecordHeader) == 24);

struct PipelineRecordDisk {
  StablePipelineKey key;
  uint8_t scale;
  uint8_t pad[7];
};
static_assert(sizeof(PipelineRecordDisk) == 56);

struct VkCacheHeader {
  char magic[8];
  uint32_t format_version;
  uint32_t vendor_id;
  uint32_t device_id;
  uint32_t driver_version;
  uint8_t uuid[VK_UUID_SIZE];
  uint64_t data_size;
  uint64_t data_hash;
};
static_assert(sizeof(VkCacheHeader) == 56);

uint64_t BuildKey() {
  const std::string_view sdk = REXGLUE_VERSION_STRING;
  return XXH3_64bits_withSeed(sdk.data(), sdk.size(), kFormatVersion);
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& out) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size == 0 || size > (512ull << 20)) {
    return false;
  }
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    return false;
  }
  out.resize(size_t(size));
  f.read(reinterpret_cast<char*>(out.data()), std::streamsize(size));
  return bool(f) && size_t(f.gcount()) == out.size();
}

bool WriteFileAtomic(const std::filesystem::path& path, std::span<const uint8_t> a,
                     std::span<const uint8_t> b) {
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) {
      return false;
    }
    f.write(reinterpret_cast<const char*>(a.data()), std::streamsize(a.size()));
    if (!b.empty()) {
      f.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
    }
    f.flush();
    if (!f) {
      f.close();
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::filesystem::remove(path, ec);
    std::filesystem::rename(tmp, path, ec);
  }
  return !ec;
}

class Reader {
 public:
  explicit Reader(std::span<const uint8_t> d) : d_(d) {}
  template <typename T>
  bool Get(T& v) {
    if (d_.size() - pos_ < sizeof(T)) {
      return false;
    }
    std::memcpy(&v, d_.data() + pos_, sizeof(T));
    pos_ += sizeof(T);
    return true;
  }
  template <typename T>
  bool GetArray(std::vector<T>& v, size_t count) {
    if ((d_.size() - pos_) / sizeof(T) < count) {
      return false;
    }
    v.resize(count);
    std::memcpy(v.data(), d_.data() + pos_, count * sizeof(T));
    pos_ += count * sizeof(T);
    return true;
  }
  bool done() const { return pos_ == d_.size(); }

 private:
  std::span<const uint8_t> d_;
  size_t pos_ = 0;
};

template <typename T>
void Put(std::vector<uint8_t>& out, const T& v) {
  const size_t at = out.size();
  out.resize(at + sizeof(T));
  std::memcpy(out.data() + at, &v, sizeof(T));
}

template <typename T>
void PutArray(std::vector<uint8_t>& out, const std::vector<T>& v) {
  const size_t at = out.size();
  out.resize(at + v.size() * sizeof(T));
  if (!v.empty()) {
    std::memcpy(out.data() + at, v.data(), v.size() * sizeof(T));
  }
}

double MsSince(uint64_t t0_ns) { return double(PerfNowNs() - t0_ns) * 1e-6; }

}  // namespace

ShaderStorage& ShaderStorage::Get() {
  static ShaderStorage instance;
  return instance;
}

void ShaderStorage::Start(const std::filesystem::path& dir,
                          const rex::ui::vulkan::VulkanDevice* device,
                          PipelineCache* pipeline_cache, uint32_t scale) {
  if (!REXCVAR_GET(ssx_native_shader_cache)) {
    REXLOG_INFO("ShaderStorage: persistent shader cache disabled (--ssx_native_shader_cache)");
    return;
  }
  if (active_.load(std::memory_order_acquire) || !device || !pipeline_cache || dir.empty()) {
    return;
  }
  const uint64_t t0 = PerfNowNs();
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec || !std::filesystem::is_directory(dir, ec)) {
    REXLOG_WARN("ShaderStorage: cannot create cache directory {} ({}); cache disabled",
                dir.string(), ec.message());
    return;
  }
  dir_ = dir;
  device_ = device;
  pipeline_cache_ = pipeline_cache;
  scale_ = scale ? scale : 1u;
  device->vulkan_instance()->functions().vkGetPhysicalDeviceProperties(device->physical_device(),
                                                                       &device_props_);
  {
    std::lock_guard lock(mutex_);
    shaders_.clear();
    shader_order_.clear();
    pipelines_.clear();
    pipeline_order_.clear();
    spirv_scale_.clear();
    dirty_ = false;
    LoadRecordsLocked(dir_ / kRecordsFile);
  }
  const std::vector<uint8_t> vk_data = LoadVkPipelineCacheFile(dir_ / kVkCacheFile);
  const bool seeded = !vk_data.empty() && pipeline_cache_->SeedVkPipelineCache(vk_data);
  REXLOG_INFO(
      "ShaderStorage: {} - loaded {} shaders ({} translations), {} pipelines, VkPipelineCache "
      "{} KiB{} in {:.1f} ms",
      dir_.string(), loaded_shaders_, loaded_mods_, loaded_pipelines_, vk_data.size() >> 10,
      vk_data.empty() ? " (none)" : (seeded ? "" : " (rejected by the driver)"), MsSince(t0));
  stop_.store(false, std::memory_order_release);
  active_.store(true, std::memory_order_release);
  prewarm_thread_ = std::thread([this]() { PrewarmMain(); });
  saver_thread_ = std::thread([this]() { SaverMain(); });
}

void ShaderStorage::Stop() {
  if (!active_.load(std::memory_order_acquire)) {
    return;
  }
  stop_.store(true, std::memory_order_release);
  {
    std::lock_guard lk(saver_mutex_);
  }
  saver_cv_.notify_all();
  if (prewarm_thread_.joinable()) {
    prewarm_thread_.join();
  }
  if (saver_thread_.joinable()) {
    saver_thread_.join();
  }
  Save();
  active_.store(false, std::memory_order_release);
}

bool ShaderStorage::LoadRecordsLocked(const std::filesystem::path& path) {
  loaded_shaders_ = loaded_mods_ = loaded_pipelines_ = 0;
  std::vector<uint8_t> file;
  if (!ReadWholeFile(path, file)) {
    return false;
  }
  auto reject = [&](const char* why) {
    REXLOG_WARN("ShaderStorage: ignoring {} ({})", path.string(), why);
    shaders_.clear();
    shader_order_.clear();
    pipelines_.clear();
    pipeline_order_.clear();
    loaded_shaders_ = loaded_mods_ = loaded_pipelines_ = 0;
    dirty_ = true;  // rewrite it at the next save
    return false;
  };
  RecordsHeader hdr{};
  if (file.size() < sizeof(hdr)) {
    return reject("truncated header");
  }
  std::memcpy(&hdr, file.data(), sizeof(hdr));
  if (std::memcmp(hdr.magic, kRecordsMagic, sizeof(kRecordsMagic)) != 0 ||
      hdr.header_size != sizeof(hdr)) {
    return reject("bad magic");
  }
  if (hdr.format_version != kFormatVersion || hdr.build_key != BuildKey()) {
    return reject("written by a different build");
  }
  if (hdr.payload_size != file.size() - sizeof(hdr)) {
    return reject("truncated payload");
  }
  const std::span<const uint8_t> payload(file.data() + sizeof(hdr), size_t(hdr.payload_size));
  if (XXH3_64bits(payload.data(), payload.size()) != hdr.payload_hash) {
    return reject("checksum mismatch");
  }
  if (hdr.shader_count > kMaxRecords || hdr.pipeline_count > kMaxRecords) {
    return reject("implausible record count");
  }
  Reader r(payload);
  for (uint32_t i = 0; i < hdr.shader_count; ++i) {
    ShaderRecordHeader sh{};
    if (!r.Get(sh) || sh.word_count == 0 || sh.word_count > kMaxUcodeWords ||
        sh.mod_count == 0 || sh.mod_count > kMaxModsPerShader ||
        (sh.type != uint8_t(xenos::ShaderType::kVertex) &&
         sh.type != uint8_t(xenos::ShaderType::kPixel)) ||
        sh.scale_x < 1 || sh.scale_x > 3 || sh.scale_y < 1 || sh.scale_y > 3) {
      return reject("bad shader record");
    }
    ShaderRecord rec;
    if (!r.GetArray(rec.ucode, sh.word_count) || !r.GetArray(rec.mods, sh.mod_count)) {
      return reject("truncated shader record");
    }
    const ShaderRecordKey key{sh.ucode_hash, sh.type, sh.scale_x, sh.scale_y};
    if (shaders_.emplace(key, std::move(rec)).second) {
      shader_order_.push_back(key);
      ++loaded_shaders_;
      loaded_mods_ += sh.mod_count;
    }
  }
  for (uint32_t i = 0; i < hdr.pipeline_count; ++i) {
    PipelineRecordDisk pr{};
    if (!r.Get(pr)) {
      return reject("truncated pipeline record");
    }
    if (pipelines_.emplace(pr.key, pr.scale).second) {
      pipeline_order_.push_back(pr.key);
      ++loaded_pipelines_;
    }
  }
  if (!r.done()) {
    return reject("trailing data");
  }
  return true;
}

std::vector<uint8_t> ShaderStorage::SerializeRecordsLocked() const {
  std::vector<uint8_t> payload;
  for (const ShaderRecordKey& key : shader_order_) {
    const ShaderRecord& rec = shaders_.at(key);
    ShaderRecordHeader sh{};
    sh.type = key.type;
    sh.scale_x = key.scale_x;
    sh.scale_y = key.scale_y;
    sh.word_count = uint32_t(rec.ucode.size());
    sh.mod_count = uint32_t(rec.mods.size());
    sh.ucode_hash = key.ucode_hash;
    Put(payload, sh);
    PutArray(payload, rec.ucode);
    PutArray(payload, rec.mods);
  }
  for (const StablePipelineKey& key : pipeline_order_) {
    PipelineRecordDisk pr{};
    pr.key = key;
    pr.scale = pipelines_.at(key);
    Put(payload, pr);
  }
  RecordsHeader hdr{};
  std::memcpy(hdr.magic, kRecordsMagic, sizeof(kRecordsMagic));
  hdr.format_version = kFormatVersion;
  hdr.header_size = sizeof(hdr);
  hdr.build_key = BuildKey();
  hdr.shader_count = uint32_t(shader_order_.size());
  hdr.pipeline_count = uint32_t(pipeline_order_.size());
  hdr.payload_size = payload.size();
  hdr.payload_hash = XXH3_64bits(payload.data(), payload.size());
  std::vector<uint8_t> out(sizeof(hdr));
  std::memcpy(out.data(), &hdr, sizeof(hdr));
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

std::vector<uint8_t> ShaderStorage::LoadVkPipelineCacheFile(
    const std::filesystem::path& path) const {
  std::vector<uint8_t> file;
  if (!ReadWholeFile(path, file)) {
    return {};
  }
  auto reject = [&](const char* why) {
    REXLOG_WARN("ShaderStorage: ignoring {} ({})", path.string(), why);
    return std::vector<uint8_t>{};
  };
  VkCacheHeader hdr{};
  if (file.size() < sizeof(hdr)) {
    return reject("truncated header");
  }
  std::memcpy(&hdr, file.data(), sizeof(hdr));
  if (std::memcmp(hdr.magic, kVkCacheMagic, sizeof(kVkCacheMagic)) != 0 ||
      hdr.format_version != kFormatVersion) {
    return reject("bad magic or version");
  }
  if (hdr.vendor_id != device_props_.vendorID || hdr.device_id != device_props_.deviceID ||
      hdr.driver_version != device_props_.driverVersion ||
      std::memcmp(hdr.uuid, device_props_.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
    return reject("different GPU or driver");
  }
  if (hdr.data_size != file.size() - sizeof(hdr)) {
    return reject("truncated data");
  }
  const uint8_t* data = file.data() + sizeof(hdr);
  if (XXH3_64bits(data, size_t(hdr.data_size)) != hdr.data_hash) {
    return reject("checksum mismatch");
  }
  // The Vulkan pipeline cache header (VkPipelineCacheHeaderVersionOne) must agree too.
  VkPipelineCacheHeaderVersionOne vk_hdr{};
  if (hdr.data_size < sizeof(vk_hdr)) {
    return reject("no Vulkan header");
  }
  std::memcpy(&vk_hdr, data, sizeof(vk_hdr));
  if (vk_hdr.headerSize < sizeof(vk_hdr) || vk_hdr.headerSize > hdr.data_size ||
      vk_hdr.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
      vk_hdr.vendorID != device_props_.vendorID || vk_hdr.deviceID != device_props_.deviceID ||
      std::memcmp(vk_hdr.pipelineCacheUUID, device_props_.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
    return reject("Vulkan header mismatch");
  }
  return std::vector<uint8_t>(data, data + hdr.data_size);
}

void ShaderStorage::Save() {
  if (!pipeline_cache_ || dir_.empty()) {
    return;
  }
  std::lock_guard io_lock(save_io_mutex_);
  const uint64_t t0 = PerfNowNs();
  std::vector<uint8_t> records;
  size_t shader_count = 0, pipeline_count = 0;
  {
    std::lock_guard lock(mutex_);
    records = SerializeRecordsLocked();
    shader_count = shader_order_.size();
    pipeline_count = pipeline_order_.size();
    dirty_ = false;
  }
  const bool records_ok = WriteFileAtomic(dir_ / kRecordsFile, records, {});

  const std::vector<uint8_t> vk_data = pipeline_cache_->GetVkPipelineCacheData();
  bool vk_ok = true;
  if (!vk_data.empty()) {
    VkCacheHeader hdr{};
    std::memcpy(hdr.magic, kVkCacheMagic, sizeof(kVkCacheMagic));
    hdr.format_version = kFormatVersion;
    hdr.vendor_id = device_props_.vendorID;
    hdr.device_id = device_props_.deviceID;
    hdr.driver_version = device_props_.driverVersion;
    std::memcpy(hdr.uuid, device_props_.pipelineCacheUUID, VK_UUID_SIZE);
    hdr.data_size = vk_data.size();
    hdr.data_hash = XXH3_64bits(vk_data.data(), vk_data.size());
    vk_ok = WriteFileAtomic(
        dir_ / kVkCacheFile,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr)), vk_data);
  }
  if (!records_ok || !vk_ok) {
    REXLOG_WARN("ShaderStorage: failed to write the cache to {}", dir_.string());
    std::lock_guard lock(mutex_);
    dirty_ = true;
    return;
  }
  REXLOG_INFO(
      "ShaderStorage: saved {} shaders, {} pipelines ({} KiB), VkPipelineCache {} KiB in "
      "{:.1f} ms",
      shader_count, pipeline_count, records.size() >> 10, vk_data.size() >> 10, MsSince(t0));
}

void ShaderStorage::SaverMain() {
  std::unique_lock lk(saver_mutex_);
  while (!stop_.load(std::memory_order_acquire)) {
    saver_cv_.wait_for(lk, kSaveInterval, [this]() { return stop_.load(); });
    if (stop_.load(std::memory_order_acquire)) {
      break;
    }
    bool dirty;
    {
      std::lock_guard lock(mutex_);
      dirty = dirty_;
    }
    if (dirty) {
      lk.unlock();
      Save();
      lk.lock();
    }
  }
}

void ShaderStorage::RecordShader(xenos::ShaderType type, uint32_t scale_x, uint32_t scale_y,
                                 uint64_t ucode_hash, std::span<const uint32_t> ucode,
                                 uint64_t modification, uint64_t spirv_hash) {
  if (!active_.load(std::memory_order_acquire) || ucode.empty() ||
      ucode.size() > kMaxUcodeWords) {
    return;
  }
  const ShaderRecordKey key{ucode_hash, uint8_t(type), uint8_t(scale_x), uint8_t(scale_y)};
  std::lock_guard lock(mutex_);
  auto [it, inserted] = shaders_.try_emplace(key);
  if (inserted) {
    it->second.ucode.assign(ucode.begin(), ucode.end());
    shader_order_.push_back(key);
  }
  auto& mods = it->second.mods;
  if (std::find(mods.begin(), mods.end(), modification) == mods.end() &&
      mods.size() < kMaxModsPerShader) {
    mods.push_back(modification);
    dirty_ = true;
  }
  spirv_scale_[spirv_hash] = uint8_t(scale_x);
}

void ShaderStorage::RecordPipeline(const StablePipelineKey& key) {
  if (!active_.load(std::memory_order_acquire)) {
    return;
  }
  std::lock_guard lock(mutex_);
  if (pipelines_.count(key)) {
    return;
  }
  uint8_t scale = 0;
  if (auto it = spirv_scale_.find(key.vs_hash); it != spirv_scale_.end()) {
    scale = it->second;
  }
  pipelines_.emplace(key, scale);
  pipeline_order_.push_back(key);
  dirty_ = true;
}

void ShaderStorage::PrewarmMain() {
  const uint64_t t0 = PerfNowNs();

  struct ShaderWork {
    ShaderRecordKey key;
    std::vector<uint32_t> ucode;
    std::vector<uint64_t> mods;
  };
  std::vector<ShaderWork> shader_work;
  std::vector<std::pair<StablePipelineKey, uint8_t>> pipeline_work;
  size_t skipped_shaders = 0;
  {
    std::lock_guard lock(mutex_);
    for (const ShaderRecordKey& key : shader_order_) {
      const bool usable = (key.scale_x == 1 && key.scale_y == 1) ||
                          (key.scale_x == scale_ && key.scale_y == scale_);
      if (!usable) {
        ++skipped_shaders;
        continue;
      }
      const ShaderRecord& rec = shaders_.at(key);
      shader_work.push_back({key, rec.ucode, rec.mods});
    }
    for (const StablePipelineKey& key : pipeline_order_) {
      pipeline_work.emplace_back(key, pipelines_.at(key));
    }
  }
  if (shader_work.empty() && pipeline_work.empty()) {
    return;
  }

  // Hashes the recorded pipelines reference: only those SPIR-V blobs are kept for phase 2.
  std::unordered_set<uint64_t> needed_hashes;
  for (const auto& [key, scale] : pipeline_work) {
    needed_hashes.insert(key.vs_hash);
    needed_hashes.insert(key.ps_hash);
  }

  const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
  const uint32_t thread_count = std::clamp(hw / 2u, 1u, 4u);
  const SpirvShaderTranslator::Features features(device_);

  std::mutex results_mutex;
  std::unordered_map<uint64_t, std::vector<uint32_t>> spirv_by_hash;
  std::unordered_map<uint64_t, uint8_t> scale_by_hash;
  std::vector<ShaderRecordKey> bad_shaders;
  std::atomic<uint64_t> translations{0}, failures{0};

  // Phase 1: re-translate the recorded shaders.
  {
    std::atomic<size_t> next{0};
    auto worker = [&](uint32_t worker_index) {
      std::unique_ptr<SpirvShaderTranslator> tr_1x, tr_scaled;
      auto translator_for = [&](uint32_t sx, uint32_t sy) -> SpirvShaderTranslator& {
        auto& slot = (sx > 1u || sy > 1u) ? tr_scaled : tr_1x;
        if (!slot) {
          slot = std::make_unique<SpirvShaderTranslator>(features, false, false, false, sx, sy);
        }
        return *slot;
      };
      if (worker_index == 0) {
        // Depth-only fragment shader of PS-less draws (ShaderManager::ResolveDrawShaders).
        const std::vector<uint8_t> bin = translator_for(1, 1).CreateDepthOnlyFragmentShader(
            SpirvShaderTranslator::Modification::DepthStencilMode::kEarlyHint);
        if (bin.size() >= 20 && (bin.size() % 4u) == 0u) {
          std::vector<uint32_t> words(bin.size() / 4u);
          std::memcpy(words.data(), bin.data(), bin.size());
          const uint64_t h = PipelineCache::SpirvHash(words);
          std::lock_guard lock(results_mutex);
          scale_by_hash[h] = 1;
          if (needed_hashes.count(h)) {
            spirv_by_hash.emplace(h, std::move(words));
          }
        }
      }
      for (size_t i; (i = next.fetch_add(1)) < shader_work.size();) {
        if (stop_.load(std::memory_order_acquire)) {
          return;
        }
        const ShaderWork& w = shader_work[i];
        if (!ShaderManager::ValidateUcodeForAnalysis(w.ucode).empty()) {
          std::lock_guard lock(results_mutex);
          bad_shaders.push_back(w.key);
          continue;
        }
        auto shader = std::make_unique<SpirvShader>(xenos::ShaderType(w.key.type),
                                                    w.key.ucode_hash, w.ucode.data(),
                                                    w.ucode.size(), std::endian::native);
        rex::string::StringBuffer disasm;
        shader->AnalyzeUcode(disasm);
        SpirvShaderTranslator& translator = translator_for(w.key.scale_x, w.key.scale_y);
        std::vector<std::pair<uint64_t, std::vector<uint32_t>>> out;
        std::vector<std::pair<uint64_t, std::vector<uint32_t>>> keep;
        for (uint64_t mod : w.mods) {
          rex::graphics::Shader::Translation* tr = shader->GetOrCreateTranslation(mod);
          if (!tr || !translator.TranslateAnalyzedShader(*tr) || !tr->is_valid()) {
            failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          const auto& bin = tr->translated_binary();
          if (bin.size() < 20 || (bin.size() % 4u) != 0u) {
            failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          std::vector<uint32_t> words(bin.size() / 4u);
          std::memcpy(words.data(), bin.data(), bin.size());
          const uint64_t h = PipelineCache::SpirvHash(words);
          if (needed_hashes.count(h)) {
            keep.emplace_back(h, words);
          }
          out.emplace_back(mod, std::move(words));
          translations.fetch_add(1, std::memory_order_relaxed);
          std::lock_guard lock(results_mutex);
          scale_by_hash[h] = w.key.scale_x;
        }
        if (!keep.empty()) {
          std::lock_guard lock(results_mutex);
          for (auto& [h, words] : keep) {
            spirv_by_hash.emplace(h, std::move(words));
          }
        }
        ShaderManager::Get().AdoptPrewarmedShader(xenos::ShaderType(w.key.type), w.key.ucode_hash,
                                                  w.key.scale_x, w.key.scale_y, std::move(shader),
                                                  std::move(out));
      }
    };
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < thread_count; ++t) {
      threads.emplace_back(worker, t);
    }
    for (auto& t : threads) {
      t.join();
    }
  }
  const double shaders_ms = MsSince(t0);
  {
    std::lock_guard lock(mutex_);
    for (const auto& [h, s] : scale_by_hash) {
      spirv_scale_.emplace(h, s);
    }
  }
  if (stop_.load(std::memory_order_acquire)) {
    return;
  }

  // Phase 2: shader modules, then pipelines into PipelineCache's pre-warm map.
  const uint64_t t1 = PerfNowNs();
  const auto& dfn = device_->functions();
  const VkDevice vk_device = device_->device();
  std::unordered_map<uint64_t, VkShaderModule> modules;
  for (const auto& [h, words] : spirv_by_hash) {
    const VkShaderModule m =
        rex::ui::vulkan::util::CreateShaderModule(device_, words.data(), words.size() * 4u);
    if (m != VK_NULL_HANDLE) {
      modules.emplace(h, m);
    }
  }
  std::vector<std::pair<StablePipelineKey, uint8_t>> runnable;
  std::vector<StablePipelineKey> stale;
  size_t other_scale = 0;
  for (const auto& entry : pipeline_work) {
    const StablePipelineKey& key = entry.first;
    const uint8_t s = entry.second;
    const bool evaluable = s == 0 || s == 1 || s == scale_;
    if (modules.count(key.vs_hash) && modules.count(key.ps_hash)) {
      runnable.push_back(entry);
    } else if (evaluable && s != 0) {
      stale.push_back(key);
    } else {
      ++other_scale;
    }
  }
  std::atomic<uint64_t> pipelines_ok{0}, pipelines_failed{0};
  {
    std::atomic<size_t> next{0};
    auto worker = [&]() {
      for (size_t i; (i = next.fetch_add(1)) < runnable.size();) {
        if (stop_.load(std::memory_order_acquire)) {
          return;
        }
        const StablePipelineKey& key = runnable[i].first;
        const VkPipelineLayout layout = pipeline_cache_->GetPrewarmLayout(key.layout_key);
        PipelineKey state;
        state.w0 = key.state0 << 48;
        state.w1 = key.w1;
        state.w2 = key.w2;
        const VkPipeline p = layout != VK_NULL_HANDLE
                                 ? pipeline_cache_->CreatePipeline(modules.at(key.vs_hash),
                                                                   modules.at(key.ps_hash),
                                                                   layout, state)
                                 : VK_NULL_HANDLE;
        if (p == VK_NULL_HANDLE) {
          pipelines_failed.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        pipeline_cache_->AddPrewarmedPipeline(key, p);
        pipelines_ok.fetch_add(1, std::memory_order_relaxed);
      }
    };
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < thread_count; ++t) {
      threads.emplace_back(worker);
    }
    for (auto& t : threads) {
      t.join();
    }
  }
  for (const auto& [h, m] : modules) {
    dfn.vkDestroyShaderModule(vk_device, m, nullptr);
  }

  // Drop records this build can no longer reproduce (ucode rejected, or pipelines whose
  // shaders translate to different SPIR-V now) so the file does not grow stale.
  if (!stop_.load(std::memory_order_acquire) && (!bad_shaders.empty() || !stale.empty())) {
    std::lock_guard lock(mutex_);
    for (const ShaderRecordKey& k : bad_shaders) {
      shaders_.erase(k);
    }
    std::erase_if(shader_order_, [&](const ShaderRecordKey& k) { return !shaders_.count(k); });
    for (const StablePipelineKey& k : stale) {
      pipelines_.erase(k);
    }
    std::erase_if(pipeline_order_,
                  [&](const StablePipelineKey& k) { return !pipelines_.count(k); });
    dirty_ = true;
  }

  REXLOG_INFO(
      "ShaderStorage: pre-warm done in {:.1f} ms on {} threads: {} shaders -> {} translations "
      "({} failed, {} skipped for another scale, {} rejected) in {:.1f} ms; {} pipelines "
      "created ({} failed, {} stale dropped, {} other scale) in {:.1f} ms",
      MsSince(t0), thread_count, shader_work.size(), translations.load(), failures.load(),
      skipped_shaders, bad_shaders.size(), shaders_ms, pipelines_ok.load(),
      pipelines_failed.load(), stale.size(), other_scale, MsSince(t1));
}

}  // namespace ssx::native
