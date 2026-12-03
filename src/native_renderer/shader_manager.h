// ssx - Native Vulkan shader manager: guest shader/vdecl registry,
// host XDK vertex-fetch & interpolator patching, and SpirvShaderTranslator cache.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/spirv_tools_context.h>

namespace ssx::native {

struct ShaderTestFailure {
  bool is_pixel = false;
  uint64_t ucode_hash = 0;
  uint32_t ucode_bytes = 0;
  std::string reason;
};

struct ShaderTestSnapshot {
  bool enabled = false;
  bool spirv_tools_active = false;
  uint64_t vs_calls = 0;
  uint64_t ps_calls = 0;
  uint64_t vs_translated_ok = 0;
  uint64_t vs_failed = 0;
  uint64_t ps_translated_ok = 0;
  uint64_t ps_failed = 0;
  uint64_t bad_headers = 0;
  uint64_t invalid_ucode = 0;
  uint64_t bad_descriptors = 0;
  uint64_t literal_prefixed = 0;
  std::vector<ShaderTestFailure> failures;
};

struct LiteralConstantSpan {
  uint16_t start_vec4_reg = 0;
  std::vector<float> values;  // host-endian floats, length = vec4_count * 4
};

struct GuestVsSlot {
  uint32_t sub_offset = 0;
  uint32_t ucode_byte_offset = 0;
  uint32_t ucode_byte_size = 0;
  uint32_t sq_program_cntl = 0;
  uint32_t sq_context_misc = 0;
  uint32_t interp_hdr20 = 0;
  uint32_t n_pre = 0;
  uint32_t n_vf = 0;
  std::vector<uint32_t> patch_table;
  std::vector<std::array<uint32_t, 3>> saved_vfetch;
  std::vector<uint32_t> unpatched_ucode_words;
  std::vector<uint32_t> unpatched_ucode_be;
};

struct GuestVertexShader {
  uint64_t host_id = 0;
  uint32_t guest_addr = 0;
  uint32_t func_addr = 0;
  uint32_t phys_addr = 0;
  uint32_t flags = 0;
  uint32_t slot_count = 1;
  std::vector<uint8_t> container_bytes;
  std::array<GuestVsSlot, 2> slots;
  std::vector<LiteralConstantSpan> literal_constants;
};

struct GuestPixelShader {
  uint64_t host_id = 0;
  uint32_t guest_addr = 0;
  uint32_t func_addr = 0;
  uint32_t phys_addr = 0;
  uint32_t flags = 0;
  uint32_t sub_offset = 0;
  uint32_t ucode_byte_offset = 0;
  uint32_t ucode_byte_size = 0;
  uint32_t sq_program_cntl = 0;
  uint32_t sq_context_misc = 0;
  uint32_t interp_hdr20 = 0;
  uint32_t sq_interpolator_cntl = 0;
  uint32_t flags_28 = 0;
  uint32_t ps_interp_sig_id = 0;
  std::vector<uint32_t> ps_in_table;
  std::vector<uint32_t> ucode_words;
  uint64_t ucode_hash = 0;
  std::vector<LiteralConstantSpan> literal_constants;
};

struct GuestVertexElem {
  uint16_t stream = 0;
  uint16_t offset = 0;
  uint32_t type = 0;
  uint8_t method = 0;
  uint8_t usage = 0;
  uint8_t usage_index = 0;
  uint8_t pad = 0;
};

struct GuestVertexDeclaration {
  uint64_t host_id = 0;
  uint32_t guest_addr = 0;
  std::array<uint8_t, 16> active_stream_mask{};
  uint64_t active_mask_lo = 0;
  uint64_t active_mask_hi = 0;
  std::vector<GuestVertexElem> elements;
};

struct NativeVsVariantKey {
  uint64_t vs_host_id = 0;
  uint64_t vdecl_host_id = 0;
  uint64_t masked_strides_lo = 0;
  uint64_t masked_strides_hi = 0;
  uint32_t ps_interp_sig_id = 0;
  uint8_t vs_slot = 0;

  bool operator==(const NativeVsVariantKey& other) const noexcept = default;
};

struct VsPatchMismatchSample {
  NativeVsVariantKey key;
  uint32_t vs_addr = 0;
  uint32_t vdecl_addr = 0;
  uint32_t ps_addr = 0;
  const char* path = "";
  uint32_t ucode_dwords = 0;
  uint32_t first_diff_dword = 0;
  uint32_t guest_word = 0;
  uint32_t host_word = 0;
  std::string note;
};

struct VsPatchTestSnapshot {
  bool enabled = false;
  uint64_t f710_calls = 0;
  uint64_t f5d0_calls = 0;
  uint64_t f3c0_calls = 0;
  uint64_t f280_interp_strip_calls = 0;
  uint64_t prebaked_calls = 0;
  uint64_t dual_slot_calls = 0;
  uint64_t slot1_calls = 0;
  uint64_t total_checks = 0;
  uint64_t total_matches = 0;
  uint64_t total_mismatches = 0;
  uint64_t sq_prog_mismatches = 0;
  uint64_t distinct_keys = 0;
  uint64_t distinct_keys_matched = 0;
  uint64_t distinct_keys_mismatched = 0;
  uint64_t vs_literal_spans = 0;
  uint64_t ps_literal_spans = 0;
  uint32_t vs_literal_min_reg = UINT32_MAX;
  uint32_t vs_literal_max_reg = 0;
  uint32_t ps_literal_min_reg = UINT32_MAX;
  uint32_t ps_literal_max_reg = 0;
  std::vector<VsPatchMismatchSample> mismatches;
};

struct TranslatedShader {
  std::span<const uint32_t> spirv_words;
  uint64_t ucode_hash = 0;
  uint64_t modification = 0;
  const rex::graphics::SpirvShader* shader = nullptr;
  const std::vector<LiteralConstantSpan>* literal_constants = nullptr;
  uint32_t sq_program_cntl = 0;
  uint32_t sq_context_misc = 0;
  uint32_t sq_interpolator_cntl = 0;

  bool valid() const noexcept { return !spirv_words.empty(); }
};

class ShaderManager {
 public:
  static ShaderManager& Get();

  // Structural pre-check of host-endian Xenos microcode before handing it to
  // Shader::AnalyzeUcode. Returns empty string if valid.
  static std::string ValidateUcodeForAnalysis(std::span<const uint32_t> words);

  void Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device, uint32_t scale_x = 1,
                  uint32_t scale_y = 1);
  void Shutdown();

  // Guest object lifecycle hooks (called in both native mode and parity test mode).
  void OnCreateVertexShader(uint8_t* base, uint32_t func_addr, uint32_t vs_obj_addr);
  void OnCreatePixelShader(uint8_t* base, uint32_t func_addr, uint32_t ps_obj_addr);
  void OnCreateVertexDeclaration(uint8_t* base, uint32_t elems_addr, uint32_t vdecl_obj_addr);
  void OnResourceReleased(uint32_t res_addr);

  uint64_t registry_generation() const noexcept {
    return registry_generation_.load(std::memory_order_acquire);
  }

  // Persistent shader cache pre-warm (shader_storage.cpp worker threads): inserts an analyzed
  // shader translated off-thread with the same translator configuration. If the draw path
  // already has an entry for the key, only the missing modifications are added.
  void AdoptPrewarmedShader(rex::graphics::xenos::ShaderType type, uint64_t ucode_hash,
                            uint32_t scale_x, uint32_t scale_y,
                            std::unique_ptr<rex::graphics::SpirvShader> shader,
                            std::vector<std::pair<uint64_t, std::vector<uint32_t>>> spirv_by_mod);
  uint32_t scale_x() const noexcept { return scale_x_; }
  uint32_t scale_y() const noexcept { return scale_y_; }

  // Native draw-path shader lookup & SPIR-V translation API.
  TranslatedShader GetVertexShader(
      uint8_t* base, uint32_t dev,
      rex::graphics::xenos::PrimitiveType prim_type =
          rex::graphics::xenos::PrimitiveType::kTriangleList,
      std::optional<uint8_t> override_stream0_dword_stride = std::nullopt);
  TranslatedShader GetPixelShader(
      uint8_t* base, uint32_t dev,
      rex::graphics::xenos::PrimitiveType prim_type =
          rex::graphics::xenos::PrimitiveType::kTriangleList);
  bool ResolveDrawShaders(uint8_t* base, uint32_t dev,
                          rex::graphics::xenos::PrimitiveType prim_type,
                          std::optional<uint8_t> override_stream0_dword_stride,
                          TranslatedShader& out_vs, TranslatedShader& out_ps,
                          uint32_t draw_scale_x = 1, uint32_t draw_scale_y = 1);

  // Pre-M1 SPIR-V shader translation smoke test (--ssx_native_shader_test).
  void OnCreateShaderForTest(bool is_pixel, uint8_t* base, uint32_t func_addr);
  ShaderTestSnapshot GetShaderTestSnapshot() const;

  // Xenos-mode host vs. guest VS patching parity test (--ssx_native_vs_patch_test).
  void RecordF710Call(uint8_t* base, uint32_t dev, bool ran_f5d0_or_f3c0);
  void VerifyGuestPatchedVsF5D0(uint8_t* base, uint32_t dev, uint32_t vs_addr,
                                uint32_t vdecl_addr, uint32_t slot);
  void VerifyGuestPatchedVsF3C0(uint8_t* base, uint32_t dev, bool interp_mismatch,
                                uint32_t vs_addr, uint32_t vdecl_addr, uint32_t vs_sub_addr,
                                uint32_t ps_sub_addr, uint32_t slot, uint32_t ring_ucode_addr,
                                uint32_t pre_sq_prog_vs, uint32_t post_sq_prog_vs);
  VsPatchTestSnapshot GetVsPatchTestSnapshot() const;
  void LogPatchTestSummary();

 private:
  ShaderManager() = default;
  ~ShaderManager() = default;
  ShaderManager(const ShaderManager&) = delete;
  ShaderManager& operator=(const ShaderManager&) = delete;

  struct NativeVsVariantKeyHash {
    size_t operator()(const NativeVsVariantKey& k) const noexcept;
  };

  struct PatchedVsVariant {
    uint64_t ucode_hash = 0;
    uint32_t patched_sq_program_cntl = 0;
    bool interp_stripped = false;
    std::vector<uint32_t> words_host;
    std::vector<uint32_t> words_be;
    rex::graphics::SpirvShader* spirv_shader = nullptr;
  };

  struct ShaderCacheKey {
    uint64_t ucode_hash = 0;
    rex::graphics::xenos::ShaderType type = rex::graphics::xenos::ShaderType::kVertex;
    uint8_t scale_x = 1;
    uint8_t scale_y = 1;
    bool operator==(const ShaderCacheKey&) const noexcept = default;
  };

  struct ShaderCacheKeyHash {
    size_t operator()(const ShaderCacheKey& k) const noexcept;
  };

  struct CachedSpirvEntry {
    std::unique_ptr<rex::graphics::SpirvShader> shader;
    std::unordered_map<uint64_t, std::vector<uint32_t>> spirv_by_mod;
    // Modifications inserted by the pre-warm and not yet requested by a draw.
    std::unordered_set<uint64_t> prewarmed_mods;
    uint8_t scale_x = 1;
    uint8_t scale_y = 1;
  };

  void EnsureTranslatorLocked();
  rex::graphics::SpirvShaderTranslator& GetTranslatorLocked(uint32_t scale_x, uint32_t scale_y);
  uint32_t InternPsInterpSignatureLocked(uint32_t interp_hdr20,
                                         std::span<const uint32_t> ps_in_table);
  std::shared_ptr<GuestVertexShader> GetOrRegisterVsLocked(uint8_t* base, uint32_t vs_addr,
                                                           uint32_t func_addr_hint);
  std::shared_ptr<GuestPixelShader> GetOrRegisterPsLocked(uint8_t* base, uint32_t ps_addr,
                                                          uint32_t func_addr_hint);
  std::shared_ptr<GuestVertexDeclaration> GetOrRegisterVDeclLocked(uint8_t* base,
                                                                   uint32_t vdecl_addr);
  const PatchedVsVariant& GetOrPatchVsVariantLocked(
      const GuestVertexShader& vs, uint8_t slot, const GuestVertexDeclaration* vdecl,
      const std::array<uint8_t, 16>& strides, const GuestPixelShader* ps, bool interp_mismatch,
      bool force_interp_strip);
  CachedSpirvEntry* GetOrAnalyzeShaderLocked(rex::graphics::xenos::ShaderType type,
                                             uint64_t ucode_hash,
                                             std::span<const uint32_t> words_host,
                                             uint32_t scale_x = 1, uint32_t scale_y = 1);
  std::span<const uint32_t> GetOrTranslateSpirvLocked(
      CachedSpirvEntry& entry, uint64_t mod_value,
      rex::graphics::SpirvShaderTranslator& translator);

  void VerifyPatchedBytesLocked(const char* path, uint8_t* base, uint32_t dev,
                                const GuestVertexShader& vs, uint8_t slot,
                                const GuestVertexDeclaration* vdecl,
                                const std::array<uint8_t, 16>& strides, const GuestPixelShader* ps,
                                bool interp_mismatch, bool force_interp_strip,
                                uint32_t guest_ucode_addr, std::optional<uint32_t> guest_sq_prog);

  mutable std::mutex mutex_;
  std::atomic<uint64_t> registry_generation_{1};
  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  uint32_t scale_x_ = 1;
  uint32_t scale_y_ = 1;
  std::unique_ptr<rex::graphics::SpirvShaderTranslator> translator_1x_;
  std::unique_ptr<rex::graphics::SpirvShaderTranslator> translator_scaled_;
  std::unique_ptr<rex::ui::vulkan::SpirvToolsContext> spirv_tools_;
  bool spirv_tools_ok_ = false;
  // --ssx_native_debug_null_ps (diagnostic): use the depth-only PS for every draw.
  bool debug_null_ps_ = false;

  uint64_t next_host_id_ = 1;
  std::unordered_map<uint32_t, std::shared_ptr<GuestVertexShader>> vs_by_addr_;
  std::unordered_map<uint32_t, std::shared_ptr<GuestPixelShader>> ps_by_addr_;
  std::unordered_map<uint32_t, std::shared_ptr<GuestVertexDeclaration>> vdecl_by_addr_;

  std::unordered_map<std::string, uint32_t> ps_interp_sig_ids_;
  uint32_t next_ps_interp_sig_id_ = 2;  // 0 = no mismatch, 1 = null PS with mismatch

  NativeVsVariantKey last_vs_key_{};
  const PatchedVsVariant* last_vs_variant_ = nullptr;
  std::unordered_map<NativeVsVariantKey, PatchedVsVariant, NativeVsVariantKeyHash> vs_variants_;
  std::unordered_map<ShaderCacheKey, CachedSpirvEntry, ShaderCacheKeyHash> analyzed_shaders_;
  std::unordered_map<uint32_t, std::vector<uint32_t>> depth_only_ps_spirv_;

  // Pre-M1 SPIR-V smoke test stats.
  bool shader_test_enabled_ = false;
  uint64_t shader_test_vs_calls_ = 0;
  uint64_t shader_test_ps_calls_ = 0;
  uint64_t shader_test_vs_ok_ = 0;
  uint64_t shader_test_vs_failed_ = 0;
  uint64_t shader_test_ps_ok_ = 0;
  uint64_t shader_test_ps_failed_ = 0;
  uint64_t shader_test_bad_headers_ = 0;
  uint64_t shader_test_invalid_ucode_ = 0;
  uint64_t shader_test_bad_descriptors_ = 0;
  uint64_t shader_test_literal_prefixed_ = 0;
  std::unordered_set<uint64_t> shader_test_vs_hashes_;
  std::unordered_set<uint64_t> shader_test_ps_hashes_;
  std::vector<ShaderTestFailure> shader_test_failures_;

  // Xenos VS patch byte-parity test stats.
  struct ParityKeyCounts {
    uint64_t matches = 0;
    uint64_t mismatches = 0;
  };
  bool patch_test_enabled_ = false;
  std::atomic<bool> patch_summary_logged_{false};
  uint64_t f710_calls_ = 0;
  uint64_t f5d0_calls_ = 0;
  uint64_t f3c0_calls_ = 0;
  uint64_t f280_calls_ = 0;
  uint64_t prebaked_calls_ = 0;
  uint64_t dual_slot_calls_ = 0;
  uint64_t slot1_calls_ = 0;
  uint64_t parity_checks_ = 0;
  uint64_t parity_matches_ = 0;
  uint64_t parity_mismatches_ = 0;
  uint64_t sq_prog_mismatches_ = 0;
  uint64_t vs_literal_spans_ = 0;
  uint64_t ps_literal_spans_ = 0;
  uint32_t vs_literal_min_reg_ = UINT32_MAX;
  uint32_t vs_literal_max_reg_ = 0;
  uint32_t ps_literal_min_reg_ = UINT32_MAX;
  uint32_t ps_literal_max_reg_ = 0;
  std::unordered_map<NativeVsVariantKey, ParityKeyCounts, NativeVsVariantKeyHash> parity_key_counts_;
  std::unordered_set<NativeVsVariantKey, NativeVsVariantKeyHash> recorded_mismatch_keys_;
  std::vector<VsPatchMismatchSample> mismatch_samples_;
};

}  // namespace ssx::native
