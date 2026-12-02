// ssx - Native Vulkan buffer manager (Milestone M1 part C).
//
// One host-visible "transient ring" buffer per submission slot. Each draw
// copies the guest vertex ranges it references into the ring and the vertex
// fetch constants are rewritten to ring dword offsets, so the ring is bound as
// SpirvShaderTranslator's `xe_shared_memory` SSBO with no translator changes
// (docs/native-renderer.md §4.2; M1 uses per-draw copies instead of a
// persistent VB heap). The same ring also holds converted index buffers and the
// per-draw uniform buffers (system/float/bool-loop/fetch constants).

#pragma once

#include <atomic>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/device.h>

namespace ssx::native {

class BufferManager {
 public:
  BufferManager() = default;
  ~BufferManager();
  BufferManager(const BufferManager&) = delete;
  BufferManager& operator=(const BufferManager&) = delete;

  bool Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device, uint32_t slot_count,
                  VkDeviceSize slot_size);
  void Shutdown();

  // Starts writing into `slot` (the caller guarantees the GPU is done with it).
  void BeginSlot(uint32_t slot);
  // Flushes host writes of the current slot (no-op on coherent memory).
  void FlushSlot();

  VkBuffer slot_buffer(uint32_t slot) const { return slots_[slot].buffer; }
  VkBuffer current_buffer() const { return slots_[current_slot_].buffer; }
  uint8_t* current_mapping() const { return slots_[current_slot_].mapping; }
  VkDeviceSize slot_size() const { return slot_size_; }
  // Bytes kept free at the end of each slot so fixed-range dynamic UBO
  // descriptors (offset + max range) never exceed the buffer.
  static constexpr VkDeviceSize kTailReserve = 64u * 1024u;

  // Returns a host pointer into the current slot or nullptr if it is full.
  uint8_t* Allocate(VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize& offset_out);
  // Same, but allocates downwards from the end of the slot (below kTailReserve). Used for
  // vertex ranges so their ring offset is large enough to address the range relative to
  // the start of the guest buffer without copying the bytes before it.
  uint8_t* AllocateTop(VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize& offset_out);

  // Copies a guest physical range into the ring. Large ranges are de-duplicated
  // within the current slot until NotifyGuestBufferWrite() is called.
  // Returns false when the ring is full.
  bool UploadGuestPhysical(const uint8_t* host_src, uint32_t guest_phys, uint32_t size_bytes,
                           VkDeviceSize& offset_out);

  // Copies only bytes [start, end) of the guest buffer at `host_buffer` / `guest_phys`
  // into the top of the ring and returns in `base_offset_out` the ring offset that
  // corresponds to buffer byte 0, so fetch addresses relative to the buffer start stay
  // valid. Bytes before `start` are copied too if the ring offset would otherwise be
  // smaller than `start` (base_offset_out can't be negative). Large ranges are
  // de-duplicated like UploadGuestPhysical. Returns false when the ring is full.
  bool UploadGuestRange(const uint8_t* host_buffer, uint32_t guest_phys, uint32_t start,
                        uint32_t end, VkDeviceSize& base_offset_out);

  // Called from VB/IB lock hooks so de-duplicated copies are refreshed.
  void NotifyGuestBufferWrite() { write_generation_.fetch_add(1, std::memory_order_relaxed); }

  uint64_t bytes_uploaded_total() const { return bytes_uploaded_total_; }
  uint64_t dedup_hits_total() const { return dedup_hits_total_; }
  uint64_t write_generation() const { return write_generation_.load(std::memory_order_relaxed); }
  VkDeviceSize high_watermark() const { return high_watermark_; }

 private:
  struct Slot {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t memory_type = 0;
    VkDeviceSize memory_size = 0;
    uint8_t* mapping = nullptr;
  };

  const rex::ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;
  std::vector<Slot> slots_;
  VkDeviceSize slot_size_ = 0;
  uint32_t current_slot_ = 0;
  VkDeviceSize current_offset_ = 0;
  VkDeviceSize top_offset_ = 0;  // lowest byte used by AllocateTop (slot_size_ - kTailReserve)
  bool coherent_ = true;

  std::atomic<uint64_t> write_generation_{0};
  uint64_t dedup_generation_ = 0;
  std::unordered_map<uint64_t, VkDeviceSize> dedup_;  // (phys << 32 | size) -> offset

  uint64_t bytes_uploaded_total_ = 0;
  uint64_t dedup_hits_total_ = 0;
  VkDeviceSize high_watermark_ = 0;
};

// Index conversion helpers (guest big-endian indices -> host little-endian
// uint32 indices with optional quad/fan expansion and restart normalization).
struct IndexConversionResult {
  uint32_t host_index_count = 0;
  rex::graphics::xenos::PrimitiveType host_prim =
      rex::graphics::xenos::PrimitiveType::kTriangleList;
  // Host primitive restart is enabled for this draw (strip topologies only, and
  // only when the guest reset index is representable for the index size).
  bool restart = false;
  // The guest index buffer contained the reset index (even if the host can't
  // use primitive restart, e.g. after fan/line-loop conversion).
  bool reset_index_seen = false;
  // Smallest / largest guest index read (reset indices excluded); min > max if none.
  uint32_t min_index = UINT32_MAX;
  uint32_t max_index = 0;
};

// Converts `count` guest indices at `src` (16 or 32 bit, `endian` swap mode)
// into `dst` (capacity must be >= GetConvertedIndexCapacity(prim, count)).
IndexConversionResult ConvertGuestIndices(const uint8_t* src, bool is_32bit,
                                          rex::graphics::xenos::Endian endian, uint32_t count,
                                          rex::graphics::xenos::PrimitiveType prim,
                                          bool restart_enabled, uint32_t restart_index,
                                          uint32_t* dst);
// Generates auto indices 0..count-1 expanded for quad lists / triangle fans.
IndexConversionResult GenerateAutoIndices(uint32_t count, rex::graphics::xenos::PrimitiveType prim,
                                          uint32_t* dst);
uint32_t GetConvertedIndexCapacity(rex::graphics::xenos::PrimitiveType prim, uint32_t count);
// True if this primitive type needs an index buffer on the host even when the
// guest draw is non-indexed.
bool PrimitiveNeedsHostIndices(rex::graphics::xenos::PrimitiveType prim);

}  // namespace ssx::native
