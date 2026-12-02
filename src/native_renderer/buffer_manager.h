// ssx - Native Vulkan buffer manager (M4: static VB/IB cache + transient rings).
//
// Manages three upload allocations:
// 1. vb_heap_ (224 MiB STORAGE_BUFFER):
//    [0 .. 128 MiB)    Persistent static vertex buffer cache (256B aligned, write-watched)
//    [128 .. 224 MiB)  4 x 24 MiB per-submission transient vertex rings (incl. DrawUP)
// 2. static_ib_ (32 MiB INDEX_BUFFER):
//    [0 .. 192 KiB)    Static uint16 quad-list index buffer (up to 65536 vertices)
//    [192 KiB .. 32 MiB) Persistent static index buffer cache (converted host indices)
// 3. ring_slots_[N] (4 x 16 MiB UNIFORM_BUFFER | INDEX_BUFFER):
//    Per-submission bump allocator for constant UBOs and transient/dynamic index buffers.

#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/device.h>

#include "native_renderer/physical_write_watcher.h"

namespace ssx::native {

namespace xenos = rex::graphics::xenos;

struct IndexConversionResult {
  xenos::PrimitiveType host_prim = xenos::PrimitiveType::kPointList;
  uint32_t host_index_count = 0;
  uint32_t min_index = UINT32_MAX;
  uint32_t max_index = 0;
  bool restart = false;
  bool reset_index_seen = false;
};

struct ResolvedIndexBuffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VkIndexType index_type = VK_INDEX_TYPE_UINT32;
  uint32_t first_index = 0;  // index element offset into buffer
  IndexConversionResult conv;
};

bool PrimitiveNeedsHostIndices(xenos::PrimitiveType prim);
uint32_t GetConvertedIndexCapacity(xenos::PrimitiveType prim, uint32_t count);

IndexConversionResult ConvertGuestIndices(const uint8_t* src, bool is_32bit, xenos::Endian endian,
                                          uint32_t count, xenos::PrimitiveType prim,
                                          bool restart_enabled, uint32_t restart_index,
                                          uint32_t* dst);

IndexConversionResult GenerateAutoIndices(uint32_t count, xenos::PrimitiveType prim,
                                          uint32_t* dst);

// Coalescing first-fit free-block list over a 32-bit byte offset range.
class OffsetFreeList {
 public:
  struct Block {
    uint32_t offset = 0;
    uint32_t size = 0;
  };

  void Reset(uint32_t base_offset, uint32_t total_size);
  bool Alloc(uint32_t size, uint32_t alignment, uint32_t& offset_out);
  void Free(uint32_t offset, uint32_t size);
  void Clear() { blocks_.clear(); }
  bool CanAlloc(uint32_t size, uint32_t alignment) const noexcept;

 private:
  std::vector<Block> blocks_;
};

class BufferManager {
 public:
  static constexpr uint32_t kVbStaticSize = 128u * 1024u * 1024u;
  static constexpr uint32_t kVbTransientSlotSize = 24u * 1024u * 1024u;
  static constexpr uint32_t kStaticQuadMaxVertices = 65536u;
  static constexpr uint32_t kStaticQuadIbBytes = (kStaticQuadMaxVertices / 4u) * 6u * 2u;  // 192 KiB
  static constexpr uint32_t kStaticIbTotalSize = 32u * 1024u * 1024u;
  static constexpr uint32_t kFastVbCacheSize = 1024u;
  static constexpr uint32_t kFastIbCacheSize = 2048u;

  BufferManager() = default;
  ~BufferManager();

  BufferManager(const BufferManager&) = delete;
  BufferManager& operator=(const BufferManager&) = delete;

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device, uint32_t slot_count,
                  VkDeviceSize ring_slot_size);
  void Shutdown();

  void SetWriteWatcher(PhysicalWriteWatcher* watcher) noexcept { watcher_ = watcher; }

  void BeginSlot(uint32_t slot, uint64_t completed_submission, uint64_t current_submission,
                 uint64_t current_frame);
  void FlushSlot();

  // Bump allocation in the current ring_slots_[slot] (used for constants and dynamic IBs).
  uint8_t* Allocate(VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize& offset_out);

  // Bump allocation in the current transient slice of vb_heap_ (used for DrawUP & dynamic VBs).
  uint8_t* AllocateVbTransient(VkDeviceSize size, VkDeviceSize alignment,
                               VkDeviceSize& heap_offset_out);

  // Resolves a guest vertex buffer into vb_heap_ (static cache hit or transient range upload).
  bool ResolveVertexBuffer(const uint8_t* host_buffer, uint32_t guest_phys, uint32_t full_bytes,
                           bool have_range, uint32_t range_start, uint32_t range_end,
                           VkDeviceSize& base_offset_out);

  // Legacy transient-only helpers (kept for completeness).
  bool UploadGuestPhysical(const uint8_t* host_src, uint32_t guest_phys, uint32_t size_bytes,
                           VkDeviceSize& offset_out);
  bool UploadGuestRange(const uint8_t* host_buffer, uint32_t guest_phys, uint32_t start,
                        uint32_t end, VkDeviceSize& base_offset_out);

  // Resolves guest indexed draw or auto-indexed quad/fan/line-loop into static_ib_ or ring.
  bool ResolveIndexedDraw(const uint8_t* src, uint32_t guest_phys, bool is_32bit,
                          xenos::Endian endian, uint32_t count, xenos::PrimitiveType prim,
                          bool restart_enabled, uint32_t reset_index, ResolvedIndexBuffer& out);
  bool ResolveAutoIndices(uint32_t count, xenos::PrimitiveType prim, ResolvedIndexBuffer& out);

  // Bumped whenever the guest unlocks a VB/IB/texture resource so same-submission dedup caches drop.
  void NotifyGuestBufferWrite() noexcept { write_generation_.fetch_add(1, std::memory_order_relaxed); }

  VkBuffer vb_heap_buffer() const noexcept { return vb_heap_.buffer; }
  VkDeviceSize vb_heap_size() const noexcept { return vb_heap_size_; }
  VkBuffer slot_buffer(uint32_t slot) const noexcept { return ring_slots_[slot].buffer; }
  VkBuffer current_buffer() const noexcept { return ring_slots_[current_slot_].buffer; }
  VkDeviceSize slot_size() const noexcept { return ring_slot_size_; }
  VkDeviceSize high_watermark() const noexcept { return high_watermark_; }
  uint64_t bytes_uploaded_total() const noexcept { return bytes_uploaded_total_; }
  uint64_t dedup_hits_total() const noexcept { return dedup_hits_total_; }
  uint64_t write_generation() const noexcept { return write_generation_.load(std::memory_order_relaxed); }
  uint64_t static_vb_hits() const noexcept { return static_vb_hits_; }
  uint64_t static_vb_lookups() const noexcept { return static_vb_lookups_; }
  uint64_t static_vb_uploads() const noexcept { return static_vb_uploads_; }
  uint64_t static_ib_hits() const noexcept { return static_ib_hits_; }
  uint64_t static_ib_lookups() const noexcept { return static_ib_lookups_; }
  uint64_t static_ib_uploads() const noexcept { return static_ib_uploads_; }

 private:
  enum class CacheState : uint8_t { kCandidate = 0, kStatic = 1, kDynamic = 2 };

  struct GpuBufferAlloc {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t memory_type = 0;
    VkDeviceSize memory_size = 0;
    uint8_t* mapping = nullptr;
    bool coherent = true;
  };

  struct DeferredFree {
    uint64_t submission = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
  };

  struct StaticVbEntry {
    uint64_t key = 0;
    CacheState state = CacheState::kCandidate;
    bool watched = false;
    uint32_t guest_phys = 0;
    uint32_t full_bytes = 0;
    uint32_t heap_offset = 0;
    uint32_t alloc_size = 0;
    uint32_t watch_epoch = 0;
    uint32_t checked_epoch = 0;
    uint64_t first_seen_frame = 0;
    uint64_t last_upload_frame = 0;
    uint64_t dynamic_until_frame = 0;
    uint64_t last_used_frame = 0;
    uint64_t last_used_submission = 0;
    StaticVbEntry* lru_prev = nullptr;
    StaticVbEntry* lru_next = nullptr;
  };

  struct FastVbSlot {
    uint64_t key = UINT64_MAX;
    StaticVbEntry* entry = nullptr;
  };

  struct StaticIbKey {
    uint32_t phys = 0;
    uint32_t count = 0;
    uint32_t flags = 0;  // is_32bit | (endian << 1) | (prim << 4) | (restart << 12)
    uint32_t reset_index = 0;

    bool operator==(const StaticIbKey& o) const noexcept {
      return phys == o.phys && count == o.count && flags == o.flags && reset_index == o.reset_index;
    }
    uint64_t Hash() const noexcept {
      uint64_t h = (uint64_t(phys) << 32) | uint64_t(count);
      h ^= (uint64_t(flags) << 32) | uint64_t(reset_index);
      h *= 0x9E3779B97F4A7C15ull;
      h ^= h >> 30;
      return h;
    }
  };

  struct StaticIbKeyHasher {
    size_t operator()(const StaticIbKey& k) const noexcept { return size_t(k.Hash()); }
  };

  struct StaticIbEntry {
    StaticIbKey key;
    uint64_t hash = 0;
    CacheState state = CacheState::kCandidate;
    bool watched = false;
    uint32_t raw_bytes = 0;
    uint32_t byte_offset = 0;
    uint32_t alloc_size = 0;
    VkIndexType index_type = VK_INDEX_TYPE_UINT32;
    uint32_t first_index = 0;
    IndexConversionResult conv;
    uint32_t watch_epoch = 0;
    uint32_t checked_epoch = 0;
    uint64_t first_seen_frame = 0;
    uint64_t last_upload_frame = 0;
    uint64_t dynamic_until_frame = 0;
    uint64_t last_used_frame = 0;
    uint64_t last_used_submission = 0;
    StaticIbEntry* lru_prev = nullptr;
    StaticIbEntry* lru_next = nullptr;
  };

  struct FastIbSlot {
    uint64_t hash = 0;
    StaticIbEntry* entry = nullptr;
  };

  bool UploadVbTransient(const uint8_t* host_buffer, uint32_t guest_phys, uint32_t full_bytes,
                         bool have_range, uint32_t range_start, uint32_t range_end,
                         VkDeviceSize& base_offset_out);
  void TouchVbLru(StaticVbEntry& e) noexcept;
  void UnlinkVbLru(StaticVbEntry& e) noexcept;
  bool EvictOldStaticVbFor(uint32_t size, uint32_t align);
  void InvalidateFastVbFor(const StaticVbEntry* entry) noexcept;

  void TouchIbLru(StaticIbEntry& e) noexcept;
  void UnlinkIbLru(StaticIbEntry& e) noexcept;
  bool EvictOldStaticIbFor(uint32_t size, uint32_t align);
  void InvalidateFastIbFor(const StaticIbEntry* entry) noexcept;

  static void MarkDirtyRange(uint64_t& min_out, uint64_t& max_out, uint64_t offset,
                             uint64_t size) noexcept;

  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  PhysicalWriteWatcher* watcher_ = nullptr;

  GpuBufferAlloc vb_heap_;
  VkDeviceSize vb_heap_size_ = 0;
  VkDeviceSize vb_slot_base_ = 0;
  VkDeviceSize vb_transient_cursor_ = 0;
  uint64_t vb_static_dirty_min_ = UINT64_MAX;
  uint64_t vb_static_dirty_max_ = 0;

  GpuBufferAlloc static_ib_;
  uint64_t ib_static_dirty_min_ = UINT64_MAX;
  uint64_t ib_static_dirty_max_ = 0;

  std::vector<GpuBufferAlloc> ring_slots_;
  VkDeviceSize ring_slot_size_ = 0;
  VkDeviceSize ring_cursor_ = 0;
  uint32_t current_slot_ = 0;
  VkDeviceSize high_watermark_ = 0;

  uint64_t completed_submission_ = 0;
  uint64_t current_submission_ = 1;
  uint64_t current_frame_ = 0;

  // Vertex transient per-submission dedup.
  std::atomic<uint64_t> write_generation_{0};
  uint64_t dedup_generation_ = 0;
  std::unordered_map<uint64_t, VkDeviceSize> vb_dedup_;  // (phys << 32 | size) -> vb_heap_ offset

  // Static VB allocator & cache.
  OffsetFreeList vb_free_list_;
  std::vector<DeferredFree> vb_deferred_frees_;
  std::unordered_map<uint64_t, StaticVbEntry> static_vbs_;
  std::array<FastVbSlot, kFastVbCacheSize> fast_vb_{};
  StaticVbEntry* vb_lru_head_ = nullptr;
  StaticVbEntry* vb_lru_tail_ = nullptr;

  // Static IB allocator & cache.
  OffsetFreeList ib_free_list_;
  std::vector<DeferredFree> ib_deferred_frees_;
  std::unordered_map<StaticIbKey, StaticIbEntry, StaticIbKeyHasher> static_ibs_;
  std::array<FastIbSlot, kFastIbCacheSize> fast_ib_{};
  StaticIbEntry* ib_lru_head_ = nullptr;
  StaticIbEntry* ib_lru_tail_ = nullptr;

  uint64_t bytes_uploaded_total_ = 0;
  uint64_t dedup_hits_total_ = 0;
  uint64_t static_vb_hits_ = 0;
  uint64_t static_vb_lookups_ = 0;
  uint64_t static_vb_uploads_ = 0;
  uint64_t static_ib_hits_ = 0;
  uint64_t static_ib_lookups_ = 0;
  uint64_t static_ib_uploads_ = 0;
};

}  // namespace ssx::native
