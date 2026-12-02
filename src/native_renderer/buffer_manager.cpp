// ssx - Native Vulkan buffer manager (M4: static VB/IB cache + transient rings).

#include "native_renderer/buffer_manager.h"

#include <algorithm>
#include <cstring>

#include <rex/logging.h>
#include <rex/math.h>
#include <rex/ui/vulkan/util.h>

namespace ssx::native {

namespace xenos = rex::graphics::xenos;

namespace {

inline uint32_t AlignUp32(uint32_t v, uint32_t align) noexcept {
  return (v + align - 1u) & ~(align - 1u);
}

inline uint32_t FastVbSlotIndex(uint64_t key) noexcept {
  const uint64_t h = (key ^ (key >> 32)) * 0x9E3779B97F4A7C15ull;
  return uint32_t(h >> 54) & (BufferManager::kFastVbCacheSize - 1u);
}

inline uint32_t SwapIndex32(uint32_t v, xenos::Endian endian) noexcept {
  switch (endian) {
    case xenos::Endian::k8in16:
      return ((v & 0x00FF00FFu) << 8) | ((v & 0xFF00FF00u) >> 8);
    case xenos::Endian::k8in32:
      return (v << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
    case xenos::Endian::k16in32:
      return (v << 16) | (v >> 16);
    default:
      return v;
  }
}

inline uint16_t SwapIndex16(uint16_t v, xenos::Endian endian) noexcept {
  if (endian == xenos::Endian::k8in16 || endian == xenos::Endian::k8in32) {
    return uint16_t((v << 8) | (v >> 8));
  }
  return v;
}

inline uint32_t SwapIndex(uint32_t v, bool is_32bit, xenos::Endian endian) noexcept {
  return is_32bit ? SwapIndex32(v, endian) : SwapIndex16(uint16_t(v), endian);
}

inline uint32_t ReadRawIndex(const uint8_t* src, bool is_32bit, uint32_t i) noexcept {
  if (is_32bit) {
    uint32_t v;
    std::memcpy(&v, src + size_t(i) * 4u, 4);
    return v;
  }
  uint16_t v;
  std::memcpy(&v, src + size_t(i) * 2u, 2);
  return v;
}

bool GuestPrimitiveUsesRestart(xenos::PrimitiveType prim) noexcept {
  switch (prim) {
    case xenos::PrimitiveType::kLineStrip:
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kTriangleStrip:
    case xenos::PrimitiveType::kLineLoop:
    case xenos::PrimitiveType::kQuadStrip:
    case xenos::PrimitiveType::kPolygon:
    case xenos::PrimitiveType::k2DLineStrip:
    case xenos::PrimitiveType::k2DTriStrip:
      return true;
    default:
      return false;
  }
}

bool CanUse16BitHostIndices(bool is_32bit, xenos::PrimitiveType prim, bool restart) noexcept {
  if (is_32bit || restart) {
    return false;
  }
  switch (prim) {
    case xenos::PrimitiveType::kPointList:
    case xenos::PrimitiveType::kLineList:
    case xenos::PrimitiveType::kTriangleList:
    case xenos::PrimitiveType::kLineStrip:
    case xenos::PrimitiveType::kTriangleStrip:
    case xenos::PrimitiveType::kTriangleFan:
    case xenos::PrimitiveType::kQuadList:
      return true;
    default:
      return false;
  }
}

template <bool kIs32Bit, xenos::Endian kEndian>
void CopyIndicesLinear32(const uint8_t* src, uint32_t count, uint32_t* dst, uint32_t& min_out,
                         uint32_t& max_out) noexcept {
  uint32_t mn = UINT32_MAX, mx = 0;
  if constexpr (kIs32Bit) {
    const auto* s32 = reinterpret_cast<const uint32_t*>(src);
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t v;
      std::memcpy(&v, s32 + i, 4);
      if constexpr (kEndian == xenos::Endian::k8in16) {
        v = ((v & 0x00FF00FFu) << 8) | ((v & 0xFF00FF00u) >> 8);
      } else if constexpr (kEndian == xenos::Endian::k8in32) {
        v = __builtin_bswap32(v);
      } else if constexpr (kEndian == xenos::Endian::k16in32) {
        v = (v << 16) | (v >> 16);
      }
      v &= 0xFFFFFFu;
      dst[i] = v;
      mn = std::min(mn, v);
      mx = std::max(mx, v);
    }
  } else {
    const auto* s16 = reinterpret_cast<const uint16_t*>(src);
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t raw;
      std::memcpy(&raw, s16 + i, 2);
      uint32_t v = raw;
      if constexpr (kEndian == xenos::Endian::k8in16 || kEndian == xenos::Endian::k8in32) {
        v = ((v & 0xFFu) << 8) | (v >> 8);
      }
      dst[i] = v;
      mn = std::min(mn, v);
      mx = std::max(mx, v);
    }
  }
  min_out = mn;
  max_out = mx;
}

template <bool kIs32Bit>
void CopyIndicesLinear32(const uint8_t* src, xenos::Endian endian, uint32_t count, uint32_t* dst,
                         uint32_t& min_out, uint32_t& max_out) noexcept {
  switch (endian) {
    case xenos::Endian::k8in16:
      CopyIndicesLinear32<kIs32Bit, xenos::Endian::k8in16>(src, count, dst, min_out, max_out);
      break;
    case xenos::Endian::k8in32:
      CopyIndicesLinear32<kIs32Bit, xenos::Endian::k8in32>(src, count, dst, min_out, max_out);
      break;
    case xenos::Endian::k16in32:
      CopyIndicesLinear32<kIs32Bit, xenos::Endian::k16in32>(src, count, dst, min_out, max_out);
      break;
    default:
      CopyIndicesLinear32<kIs32Bit, xenos::Endian::kNone>(src, count, dst, min_out, max_out);
      break;
  }
}

template <bool kSwap16>
void CopyIndicesLinear16(const uint16_t* s16, uint32_t count, uint16_t* dst, uint32_t& min_out,
                         uint32_t& max_out) noexcept {
  uint32_t mn = UINT32_MAX, mx = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint16_t v;
    std::memcpy(&v, s16 + i, 2);
    if constexpr (kSwap16) {
      v = uint16_t((v << 8) | (v >> 8));
    }
    dst[i] = v;
    mn = std::min(mn, uint32_t(v));
    mx = std::max(mx, uint32_t(v));
  }
  min_out = mn;
  max_out = mx;
}

IndexConversionResult ConvertGuestIndices16(const uint8_t* src, xenos::Endian endian,
                                            uint32_t count, xenos::PrimitiveType prim,
                                            uint16_t* dst) noexcept {
  IndexConversionResult result;
  const bool swap16 = endian == xenos::Endian::k8in16 || endian == xenos::Endian::k8in32;
  const auto* s16 = reinterpret_cast<const uint16_t*>(src);
  uint32_t mn = UINT32_MAX, mx = 0;
  auto load16 = [&](uint32_t idx) -> uint16_t {
    uint16_t v;
    std::memcpy(&v, s16 + idx, 2);
    if (swap16) {
      v = uint16_t((v << 8) | (v >> 8));
    }
    mn = std::min(mn, uint32_t(v));
    mx = std::max(mx, uint32_t(v));
    return v;
  };
  if (prim == xenos::PrimitiveType::kQuadList) {
    const uint32_t quads = count / 4u;
    for (uint32_t q = 0; q < quads; ++q) {
      const uint16_t i0 = load16(q * 4u + 0u);
      const uint16_t i1 = load16(q * 4u + 1u);
      const uint16_t i2 = load16(q * 4u + 2u);
      const uint16_t i3 = load16(q * 4u + 3u);
      uint16_t* o = dst + q * 6u;
      o[0] = i0;
      o[1] = i1;
      o[2] = i2;
      o[3] = i0;
      o[4] = i2;
      o[5] = i3;
    }
    result.host_index_count = quads * 6u;
    result.host_prim = xenos::PrimitiveType::kTriangleList;
  } else if (prim == xenos::PrimitiveType::kTriangleFan) {
    uint32_t out = 0;
    uint16_t first = 0;
    uint16_t prev = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const uint16_t v = load16(i);
      if (i == 0u) {
        first = v;
      } else if (i == 1u) {
        prev = v;
      } else {
        dst[out++] = prev;
        dst[out++] = v;
        dst[out++] = first;
        prev = v;
      }
    }
    result.host_index_count = out;
    result.host_prim = xenos::PrimitiveType::kTriangleList;
  } else {
    if (swap16) {
      CopyIndicesLinear16<true>(s16, count, dst, mn, mx);
    } else {
      CopyIndicesLinear16<false>(s16, count, dst, mn, mx);
    }
    result.host_index_count = count;
    result.host_prim = prim;
  }
  result.min_index = mn;
  result.max_index = mx;
  return result;
}

}  // namespace

// ---------------------------------------------------------------------------
// OffsetFreeList
// ---------------------------------------------------------------------------

void OffsetFreeList::Reset(uint32_t base_offset, uint32_t total_size) {
  blocks_.clear();
  if (total_size > 0u) {
    blocks_.push_back({base_offset, total_size});
  }
}

bool OffsetFreeList::CanAlloc(uint32_t size, uint32_t alignment) const noexcept {
  for (const Block& b : blocks_) {
    const uint32_t aligned = AlignUp32(b.offset, alignment);
    const uint32_t pad = aligned - b.offset;
    if (b.size >= pad && b.size - pad >= size) {
      return true;
    }
  }
  return false;
}

bool OffsetFreeList::Alloc(uint32_t size, uint32_t alignment, uint32_t& offset_out) {
  if (size == 0u) {
    size = alignment;
  }
  for (size_t i = 0; i < blocks_.size(); ++i) {
    Block& b = blocks_[i];
    const uint32_t aligned = AlignUp32(b.offset, alignment);
    const uint32_t pad = aligned - b.offset;
    if (b.size < pad || b.size - pad < size) {
      continue;
    }
    const uint32_t end_block = b.offset + b.size;
    const uint32_t end_alloc = aligned + size;
    const uint32_t tail = end_block - end_alloc;
    offset_out = aligned;
    if (pad == 0u && tail == 0u) {
      blocks_.erase(blocks_.begin() + ptrdiff_t(i));
    } else if (pad == 0u) {
      b.offset = end_alloc;
      b.size = tail;
    } else if (tail == 0u) {
      b.size = pad;
    } else {
      b.size = pad;
      blocks_.insert(blocks_.begin() + ptrdiff_t(i + 1u), {end_alloc, tail});
    }
    return true;
  }
  return false;
}

void OffsetFreeList::Free(uint32_t offset, uint32_t size) {
  if (size == 0u) {
    return;
  }
  auto it = std::lower_bound(blocks_.begin(), blocks_.end(), offset,
                             [](const Block& b, uint32_t off) { return b.offset < off; });
  const size_t idx = size_t(it - blocks_.begin());
  it = blocks_.insert(it, {offset, size});
  // Coalesce with next block.
  if (idx + 1u < blocks_.size()) {
    Block& cur = blocks_[idx];
    const Block& nxt = blocks_[idx + 1u];
    if (cur.offset + cur.size == nxt.offset) {
      cur.size += nxt.size;
      blocks_.erase(blocks_.begin() + ptrdiff_t(idx + 1u));
    }
  }
  // Coalesce with previous block.
  if (idx > 0u) {
    Block& prev = blocks_[idx - 1u];
    const Block& cur = blocks_[idx];
    if (prev.offset + prev.size == cur.offset) {
      prev.size += cur.size;
      blocks_.erase(blocks_.begin() + ptrdiff_t(idx));
    }
  }
}

// ---------------------------------------------------------------------------
// BufferManager lifecycle
// ---------------------------------------------------------------------------

BufferManager::~BufferManager() { Shutdown(); }

bool BufferManager::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                               uint32_t slot_count, VkDeviceSize ring_slot_size) {
  Shutdown();
  vulkan_device_ = vulkan_device;
  ring_slot_size_ = ring_slot_size;
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();

  auto create_and_map = [&](VkDeviceSize size, VkBufferUsageFlags usage, const char* label,
                            GpuBufferAlloc& out) -> bool {
    if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vulkan_device_, size, usage, rex::ui::vulkan::util::MemoryPurpose::kUpload, out.buffer,
            out.memory, &out.memory_type, &out.memory_size)) {
      REXLOG_ERROR("BufferManager: failed to create {} ({} MiB)", label, size >> 20);
      return false;
    }
    void* mapping = nullptr;
    if (dfn.vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &mapping) != VK_SUCCESS) {
      REXLOG_ERROR("BufferManager: vkMapMemory failed for {}", label);
      return false;
    }
    out.mapping = static_cast<uint8_t*>(mapping);
    out.coherent =
        (vulkan_device_->memory_types().host_coherent & (uint32_t(1) << out.memory_type)) != 0u;
    return true;
  };

  vb_heap_size_ = VkDeviceSize(kVbStaticSize) + VkDeviceSize(slot_count) * kVbTransientSlotSize;
  if (!create_and_map(vb_heap_size_, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "vb_heap", vb_heap_)) {
    Shutdown();
    return false;
  }

  if (!create_and_map(kStaticIbTotalSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, "static_ib",
                      static_ib_)) {
    Shutdown();
    return false;
  }
  // Pre-generate static uint16 quad-list index buffer at offset 0.
  {
    auto* qdst = reinterpret_cast<uint16_t*>(static_ib_.mapping);
    const uint32_t quads = kStaticQuadMaxVertices / 4u;
    for (uint32_t q = 0; q < quads; ++q) {
      const uint16_t b = uint16_t(q * 4u);
      qdst[q * 6u + 0u] = b;
      qdst[q * 6u + 1u] = uint16_t(b + 1u);
      qdst[q * 6u + 2u] = uint16_t(b + 2u);
      qdst[q * 6u + 3u] = b;
      qdst[q * 6u + 4u] = uint16_t(b + 2u);
      qdst[q * 6u + 5u] = uint16_t(b + 3u);
    }
    if (!static_ib_.coherent) {
      rex::ui::vulkan::util::FlushMappedMemoryRange(vulkan_device_, static_ib_.memory,
                                                    static_ib_.memory_type, 0,
                                                    static_ib_.memory_size, kStaticQuadIbBytes);
    }
  }

  ring_slots_.resize(slot_count);
  for (GpuBufferAlloc& slot : ring_slots_) {
    if (!create_and_map(ring_slot_size_,
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                        "ring_slot", slot)) {
      Shutdown();
      return false;
    }
  }

  vb_free_list_.Reset(0u, kVbStaticSize);
  ib_free_list_.Reset(kStaticQuadIbBytes, kStaticIbTotalSize - kStaticQuadIbBytes);
  fast_vb_.fill({});
  fast_ib_.fill({});
  current_slot_ = 0;
  vb_slot_base_ = kVbStaticSize;
  vb_transient_cursor_ = 0;
  ring_cursor_ = 0;
  vb_static_dirty_min_ = UINT64_MAX;
  vb_static_dirty_max_ = 0;
  ib_static_dirty_min_ = UINT64_MAX;
  ib_static_dirty_max_ = 0;
  REXLOG_INFO(
      "BufferManager: vb_heap={} MiB ({} static + {}x{} transient), static_ib={} MiB, "
      "ring={}x{} MiB (coherent={}/{}/{})",
      vb_heap_size_ >> 20, kVbStaticSize >> 20, slot_count, kVbTransientSlotSize >> 20,
      kStaticIbTotalSize >> 20, slot_count, ring_slot_size_ >> 20, vb_heap_.coherent,
      static_ib_.coherent, ring_slots_[0].coherent);
  return true;
}

void BufferManager::Shutdown() {
  if (vulkan_device_) {
    const auto& dfn = vulkan_device_->functions();
    const VkDevice device = vulkan_device_->device();
    auto destroy_alloc = [&](GpuBufferAlloc& a) {
      if (a.mapping) {
        dfn.vkUnmapMemory(device, a.memory);
        a.mapping = nullptr;
      }
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, a.buffer);
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, a.memory);
    };
    for (GpuBufferAlloc& slot : ring_slots_) {
      destroy_alloc(slot);
    }
    destroy_alloc(static_ib_);
    destroy_alloc(vb_heap_);
  }
  ring_slots_.clear();
  vb_dedup_.clear();
  static_vbs_.clear();
  static_ibs_.clear();
  vb_deferred_frees_.clear();
  ib_deferred_frees_.clear();
  vb_free_list_.Clear();
  ib_free_list_.Clear();
  vb_lru_head_ = nullptr;
  vb_lru_tail_ = nullptr;
  ib_lru_head_ = nullptr;
  ib_lru_tail_ = nullptr;
  fast_vb_.fill({});
  fast_ib_.fill({});
  vulkan_device_ = nullptr;
}

void BufferManager::BeginSlot(uint32_t slot, uint64_t completed_submission,
                              uint64_t current_submission, uint64_t current_frame) {
  current_slot_ = slot;
  completed_submission_ = completed_submission;
  current_submission_ = current_submission;
  current_frame_ = current_frame;
  vb_slot_base_ = VkDeviceSize(kVbStaticSize) + VkDeviceSize(slot) * kVbTransientSlotSize;
  vb_transient_cursor_ = 0;
  ring_cursor_ = 0;
  vb_dedup_.clear();
  dedup_generation_ = write_generation_.load(std::memory_order_relaxed);

  // Reclaim deferred static frees whose GPU submissions have completed.
  size_t i = 0;
  while (i < vb_deferred_frees_.size()) {
    if (vb_deferred_frees_[i].submission <= completed_submission) {
      vb_free_list_.Free(vb_deferred_frees_[i].offset, vb_deferred_frees_[i].size);
      vb_deferred_frees_[i] = vb_deferred_frees_.back();
      vb_deferred_frees_.pop_back();
    } else {
      ++i;
    }
  }
  i = 0;
  while (i < ib_deferred_frees_.size()) {
    if (ib_deferred_frees_[i].submission <= completed_submission) {
      ib_free_list_.Free(ib_deferred_frees_[i].offset, ib_deferred_frees_[i].size);
      ib_deferred_frees_[i] = ib_deferred_frees_.back();
      ib_deferred_frees_.pop_back();
    } else {
      ++i;
    }
  }
}

void BufferManager::MarkDirtyRange(uint64_t& min_out, uint64_t& max_out, uint64_t offset,
                                   uint64_t size) noexcept {
  min_out = std::min(min_out, offset);
  max_out = std::max(max_out, offset + size);
}

void BufferManager::FlushSlot() {
  if (!vulkan_device_) {
    return;
  }
  if (!vb_heap_.coherent && vb_heap_.memory != VK_NULL_HANDLE) {
    if (vb_static_dirty_min_ < vb_static_dirty_max_) {
      rex::ui::vulkan::util::FlushMappedMemoryRange(
          vulkan_device_, vb_heap_.memory, vb_heap_.memory_type, vb_static_dirty_min_,
          vb_heap_.memory_size, vb_static_dirty_max_ - vb_static_dirty_min_);
      vb_static_dirty_min_ = UINT64_MAX;
      vb_static_dirty_max_ = 0;
    }
    if (vb_transient_cursor_ > 0) {
      rex::ui::vulkan::util::FlushMappedMemoryRange(
          vulkan_device_, vb_heap_.memory, vb_heap_.memory_type, vb_slot_base_,
          vb_heap_.memory_size, vb_transient_cursor_);
    }
  }
  if (!static_ib_.coherent && static_ib_.memory != VK_NULL_HANDLE &&
      ib_static_dirty_min_ < ib_static_dirty_max_) {
    rex::ui::vulkan::util::FlushMappedMemoryRange(
        vulkan_device_, static_ib_.memory, static_ib_.memory_type, ib_static_dirty_min_,
        static_ib_.memory_size, ib_static_dirty_max_ - ib_static_dirty_min_);
    ib_static_dirty_min_ = UINT64_MAX;
    ib_static_dirty_max_ = 0;
  }
  if (!ring_slots_.empty()) {
    const GpuBufferAlloc& slot = ring_slots_[current_slot_];
    if (!slot.coherent && ring_cursor_ > 0) {
      rex::ui::vulkan::util::FlushMappedMemoryRange(vulkan_device_, slot.memory, slot.memory_type,
                                                    0, slot.memory_size, ring_cursor_);
    }
  }
}

uint8_t* BufferManager::Allocate(VkDeviceSize size, VkDeviceSize alignment,
                                 VkDeviceSize& offset_out) {
  if (ring_slots_.empty()) {
    return nullptr;
  }
  alignment = std::max<VkDeviceSize>(alignment, 4);
  const VkDeviceSize offset = (ring_cursor_ + alignment - 1) & ~(alignment - 1);
  if (offset + size > ring_slot_size_) {
    return nullptr;
  }
  ring_cursor_ = offset + size;
  high_watermark_ = std::max(high_watermark_, ring_cursor_ + vb_transient_cursor_);
  offset_out = offset;
  return ring_slots_[current_slot_].mapping + offset;
}

uint8_t* BufferManager::AllocateVbTransient(VkDeviceSize size, VkDeviceSize alignment,
                                            VkDeviceSize& heap_offset_out) {
  if (!vb_heap_.mapping) {
    return nullptr;
  }
  alignment = std::max<VkDeviceSize>(alignment, 4);
  const VkDeviceSize offset = (vb_transient_cursor_ + alignment - 1) & ~(alignment - 1);
  if (offset + size > kVbTransientSlotSize) {
    return nullptr;
  }
  vb_transient_cursor_ = offset + size;
  high_watermark_ = std::max(high_watermark_, ring_cursor_ + vb_transient_cursor_);
  heap_offset_out = vb_slot_base_ + offset;
  return vb_heap_.mapping + heap_offset_out;
}

// ---------------------------------------------------------------------------
// Vertex buffers (static cache + transient fallback)
// ---------------------------------------------------------------------------

void BufferManager::UnlinkVbLru(StaticVbEntry& e) noexcept {
  if (e.lru_prev) {
    e.lru_prev->lru_next = e.lru_next;
  } else if (vb_lru_head_ == &e) {
    vb_lru_head_ = e.lru_next;
  }
  if (e.lru_next) {
    e.lru_next->lru_prev = e.lru_prev;
  } else if (vb_lru_tail_ == &e) {
    vb_lru_tail_ = e.lru_prev;
  }
  e.lru_prev = nullptr;
  e.lru_next = nullptr;
}

void BufferManager::TouchVbLru(StaticVbEntry& e) noexcept {
  if (vb_lru_tail_ == &e) {
    return;
  }
  UnlinkVbLru(e);
  e.lru_prev = vb_lru_tail_;
  e.lru_next = nullptr;
  if (vb_lru_tail_) {
    vb_lru_tail_->lru_next = &e;
  } else {
    vb_lru_head_ = &e;
  }
  vb_lru_tail_ = &e;
}

void BufferManager::InvalidateFastVbFor(const StaticVbEntry* entry) noexcept {
  FastVbSlot& slot = fast_vb_[FastVbSlotIndex(entry->key)];
  if (slot.entry == entry) {
    slot = {};
  }
}

bool BufferManager::EvictOldStaticVbFor(uint32_t size, uint32_t align) {
  StaticVbEntry* cur = vb_lru_head_;
  while (cur) {
    StaticVbEntry* next = cur->lru_next;
    if (cur->state == CacheState::kStatic && cur->last_used_submission <= completed_submission_) {
      vb_free_list_.Free(cur->heap_offset, cur->alloc_size);
      cur->state = CacheState::kCandidate;
      cur->watched = false;
      cur->heap_offset = 0;
      cur->alloc_size = 0;
      cur->first_seen_frame = current_frame_;
      UnlinkVbLru(*cur);
      if (vb_free_list_.CanAlloc(size, align)) {
        return true;
      }
    }
    cur = next;
  }
  return false;
}

bool BufferManager::UploadVbTransient(const uint8_t* host_buffer, uint32_t guest_phys,
                                      uint32_t full_bytes, bool have_range, uint32_t range_start,
                                      uint32_t range_end, VkDeviceSize& base_offset_out) {
  if (dedup_generation_ != write_generation_.load(std::memory_order_relaxed)) {
    vb_dedup_.clear();
    dedup_generation_ = write_generation_.load(std::memory_order_relaxed);
  }
  uint32_t copy_start = 0;
  uint32_t copy_end = full_bytes;
  if (have_range && range_start < full_bytes) {
    copy_start = range_start & ~3u;
    copy_end = std::min(range_end, full_bytes);
  }
  const uint32_t size = copy_end > copy_start ? (copy_end - copy_start) : 0u;
  constexpr uint32_t kDedupMinBytes = 64u * 1024u;
  const uint64_t dedup_key = (uint64_t(guest_phys + copy_start) << 32) | size;
  if (size >= kDedupMinBytes) {
    if (auto it = vb_dedup_.find(dedup_key); it != vb_dedup_.end() && it->second >= copy_start) {
      base_offset_out = it->second - copy_start;
      ++dedup_hits_total_;
      return true;
    }
  }
  VkDeviceSize heap_offset = 0;
  uint8_t* dst = AllocateVbTransient(std::max(size, 4u), 256, heap_offset);
  if (!dst || heap_offset < copy_start) {
    return false;
  }
  if (size > 0u) {
    std::memcpy(dst, host_buffer + copy_start, size);
    bytes_uploaded_total_ += size;
  }
  if (size >= kDedupMinBytes) {
    vb_dedup_.emplace(dedup_key, heap_offset);
  }
  base_offset_out = heap_offset - copy_start;
  return true;
}

bool BufferManager::UploadGuestPhysical(const uint8_t* host_src, uint32_t guest_phys,
                                        uint32_t size_bytes, VkDeviceSize& offset_out) {
  return UploadVbTransient(host_src, guest_phys, size_bytes, false, 0u, size_bytes, offset_out);
}

bool BufferManager::UploadGuestRange(const uint8_t* host_buffer, uint32_t guest_phys,
                                     uint32_t start, uint32_t end,
                                     VkDeviceSize& base_offset_out) {
  return UploadVbTransient(host_buffer, guest_phys, end, true, start, end, base_offset_out);
}

bool BufferManager::ResolveVertexBuffer(const uint8_t* host_buffer, uint32_t guest_phys,
                                        uint32_t full_bytes, bool have_range, uint32_t range_start,
                                        uint32_t range_end, VkDeviceSize& base_offset_out) {
  if (full_bytes == 0u) {
    base_offset_out = vb_slot_base_;
    return true;
  }
  ++static_vb_lookups_;
  const uint64_t key = (uint64_t(guest_phys) << 32) | uint64_t(full_bytes);
  FastVbSlot& fast = fast_vb_[FastVbSlotIndex(key)];
  StaticVbEntry* entry = (fast.entry && fast.key == key) ? fast.entry : nullptr;
  if (!entry) {
    auto it = static_vbs_.find(key);
    if (it != static_vbs_.end()) {
      entry = &it->second;
      fast.key = key;
      fast.entry = entry;
    }
  }

  if (entry) {
    if (entry->state == CacheState::kStatic) {
      bool dirty = true;
      if (watcher_ && entry->watched) {
        if (watcher_->IsBlocksCleanFast(guest_phys, full_bytes, entry->watch_epoch,
                                        entry->checked_epoch) ||
            !watcher_->IsRangeDirty(guest_phys, full_bytes, entry->watch_epoch,
                                    entry->checked_epoch)) {
          dirty = false;
        }
      }
      if (!dirty) {
        entry->last_used_submission = current_submission_;
        if (entry->last_used_frame != current_frame_) {
          entry->last_used_frame = current_frame_;
          TouchVbLru(*entry);
        }
        base_offset_out = entry->heap_offset;
        ++static_vb_hits_;
        return true;
      }
      // Static VB was modified by guest CPU.
      UnlinkVbLru(*entry);
      if (current_frame_ - entry->last_upload_frame <= 10u) {
        // Rewritten frequently -> demote to transient ring path.
        if (entry->alloc_size > 0u) {
          vb_deferred_frees_.push_back(
              {entry->last_used_submission, entry->heap_offset, entry->alloc_size});
        }
        entry->state = CacheState::kDynamic;
        entry->dynamic_until_frame = current_frame_ + 120u;
        entry->watched = false;
        entry->heap_offset = 0;
        entry->alloc_size = 0;
        return UploadVbTransient(host_buffer, guest_phys, full_bytes, have_range, range_start,
                                 range_end, base_offset_out);
      }
      // Occasional rewrite -> allocate fresh slot (never overwrite in-flight GPU memory).
      if (entry->alloc_size > 0u) {
        if (entry->last_used_submission <= completed_submission_) {
          vb_free_list_.Free(entry->heap_offset, entry->alloc_size);
        } else {
          vb_deferred_frees_.push_back(
              {entry->last_used_submission, entry->heap_offset, entry->alloc_size});
        }
        entry->heap_offset = 0;
        entry->alloc_size = 0;
      }
      entry->state = CacheState::kCandidate;
      entry->watched = false;
      entry->first_seen_frame = current_frame_;
      return UploadVbTransient(host_buffer, guest_phys, full_bytes, have_range, range_start,
                               range_end, base_offset_out);
    }

    if (entry->state == CacheState::kDynamic) {
      if (current_frame_ < entry->dynamic_until_frame) {
        return UploadVbTransient(host_buffer, guest_phys, full_bytes, have_range, range_start,
                                 range_end, base_offset_out);
      }
      entry->state = CacheState::kCandidate;
      entry->first_seen_frame = current_frame_;
      return UploadVbTransient(host_buffer, guest_phys, full_bytes, have_range, range_start,
                               range_end, base_offset_out);
    }

    // CacheState::kCandidate: promote to static once seen untouched across at least 2 frames.
    if (watcher_ && watcher_->is_attached() && current_frame_ > entry->first_seen_frame &&
        full_bytes <= 16u * 1024u * 1024u) {
      const uint32_t aligned = AlignUp32(full_bytes, 256u);
      uint32_t heap_off = 0;
      if (vb_free_list_.Alloc(aligned, 256u, heap_off) ||
          (EvictOldStaticVbFor(aligned, 256u) && vb_free_list_.Alloc(aligned, 256u, heap_off))) {
        const uint32_t watch_epoch = watcher_->ArmRange(guest_phys, full_bytes);
        if (watch_epoch != 0u) {
          std::memcpy(vb_heap_.mapping + heap_off, host_buffer, full_bytes);
          MarkDirtyRange(vb_static_dirty_min_, vb_static_dirty_max_, heap_off, full_bytes);
          bytes_uploaded_total_ += full_bytes;
          entry->state = CacheState::kStatic;
          entry->watched = true;
          entry->heap_offset = heap_off;
          entry->alloc_size = aligned;
          entry->watch_epoch = watch_epoch;
          entry->checked_epoch = watch_epoch;
          entry->last_upload_frame = current_frame_;
          entry->last_used_frame = current_frame_;
          entry->last_used_submission = current_submission_;
          TouchVbLru(*entry);
          base_offset_out = heap_off;
          ++static_vb_uploads_;
          return true;
        }
        vb_free_list_.Free(heap_off, aligned);
      }
    }
    return UploadVbTransient(host_buffer, guest_phys, full_bytes, have_range, range_start,
                             range_end, base_offset_out);
  }

  // First time seeing this (guest_phys, full_bytes): record as candidate when watcher is active.
  if (watcher_ && watcher_->is_attached()) {
    if (static_vbs_.size() >= 8192u) {
      for (auto it = static_vbs_.begin(); it != static_vbs_.end();) {
        if (it->second.state != CacheState::kStatic &&
            current_frame_ - it->second.first_seen_frame > 300u) {
          InvalidateFastVbFor(&it->second);
          it = static_vbs_.erase(it);
        } else {
          ++it;
        }
      }
    }
    auto [it, inserted] = static_vbs_.emplace(key, StaticVbEntry{});
    StaticVbEntry& new_e = it->second;
    new_e.key = key;
    new_e.guest_phys = guest_phys;
    new_e.full_bytes = full_bytes;
    new_e.state = CacheState::kCandidate;
    new_e.first_seen_frame = current_frame_;
    fast.key = key;
    fast.entry = &new_e;
  }
  return UploadVbTransient(host_buffer, guest_phys, full_bytes, have_range, range_start,
                           range_end, base_offset_out);
}

// ---------------------------------------------------------------------------
// Index conversion & static IB cache
// ---------------------------------------------------------------------------

void BufferManager::UnlinkIbLru(StaticIbEntry& e) noexcept {
  if (e.lru_prev) {
    e.lru_prev->lru_next = e.lru_next;
  } else if (ib_lru_head_ == &e) {
    ib_lru_head_ = e.lru_next;
  }
  if (e.lru_next) {
    e.lru_next->lru_prev = e.lru_prev;
  } else if (ib_lru_tail_ == &e) {
    ib_lru_tail_ = e.lru_prev;
  }
  e.lru_prev = nullptr;
  e.lru_next = nullptr;
}

void BufferManager::TouchIbLru(StaticIbEntry& e) noexcept {
  if (ib_lru_tail_ == &e) {
    return;
  }
  UnlinkIbLru(e);
  e.lru_prev = ib_lru_tail_;
  e.lru_next = nullptr;
  if (ib_lru_tail_) {
    ib_lru_tail_->lru_next = &e;
  } else {
    ib_lru_head_ = &e;
  }
  ib_lru_tail_ = &e;
}

void BufferManager::InvalidateFastIbFor(const StaticIbEntry* entry) noexcept {
  FastIbSlot& slot = fast_ib_[size_t(entry->hash) & (kFastIbCacheSize - 1u)];
  if (slot.entry == entry) {
    slot = {};
  }
}

bool BufferManager::EvictOldStaticIbFor(uint32_t size, uint32_t align) {
  StaticIbEntry* cur = ib_lru_head_;
  while (cur) {
    StaticIbEntry* next = cur->lru_next;
    if (cur->state == CacheState::kStatic && cur->last_used_submission <= completed_submission_) {
      ib_free_list_.Free(cur->byte_offset, cur->alloc_size);
      cur->state = CacheState::kCandidate;
      cur->watched = false;
      cur->byte_offset = 0;
      cur->alloc_size = 0;
      cur->first_seen_frame = current_frame_;
      UnlinkIbLru(*cur);
      if (ib_free_list_.CanAlloc(size, align)) {
        return true;
      }
    }
    cur = next;
  }
  return false;
}

bool BufferManager::ResolveAutoIndices(uint32_t count, xenos::PrimitiveType prim,
                                         ResolvedIndexBuffer& out) {
  ++static_ib_lookups_;
  if (prim == xenos::PrimitiveType::kQuadList && count <= kStaticQuadMaxVertices) {
    const uint32_t quads = count / 4u;
    out.buffer = static_ib_.buffer;
    out.index_type = VK_INDEX_TYPE_UINT16;
    out.first_index = 0u;
    out.conv.host_prim = xenos::PrimitiveType::kTriangleList;
    out.conv.host_index_count = quads * 6u;
    out.conv.min_index = quads ? 0u : UINT32_MAX;
    out.conv.max_index = quads ? (quads * 4u - 1u) : 0u;
    out.conv.restart = false;
    out.conv.reset_index_seen = false;
    ++static_ib_hits_;
    return true;
  }
  const uint32_t capacity = GetConvertedIndexCapacity(prim, count);
  VkDeviceSize index_offset = 0;
  uint32_t* dst = reinterpret_cast<uint32_t*>(
      Allocate(std::max(capacity, 1u) * 4u, 4, index_offset));
  if (!dst) {
    return false;
  }
  out.buffer = ring_slots_[current_slot_].buffer;
  out.index_type = VK_INDEX_TYPE_UINT32;
  out.first_index = uint32_t(index_offset >> 2);
  out.conv = GenerateAutoIndices(count, prim, dst);
  return true;
}

bool BufferManager::ResolveIndexedDraw(const uint8_t* src, uint32_t guest_phys, bool is_32bit,
                                         xenos::Endian endian, uint32_t count,
                                         xenos::PrimitiveType prim, bool restart_enabled,
                                         uint32_t reset_index, ResolvedIndexBuffer& out) {
  if (count == 0u) {
    out = {};
    return true;
  }
  ++static_ib_lookups_;
  const bool restart = restart_enabled && GuestPrimitiveUsesRestart(prim) &&
                       (is_32bit || reset_index <= UINT16_MAX);
  const bool use_16bit = CanUse16BitHostIndices(is_32bit, prim, restart);
  const uint32_t raw_bytes = count * (is_32bit ? 4u : 2u);
  const uint32_t capacity = GetConvertedIndexCapacity(prim, count);

  StaticIbKey key;
  key.phys = guest_phys;
  key.count = count;
  key.flags = (is_32bit ? 1u : 0u) | ((uint32_t(endian) & 3u) << 1) |
              ((uint32_t(prim) & 0x3Fu) << 4) | (restart ? (1u << 12) : 0u);
  key.reset_index = restart ? reset_index : 0u;
  const uint64_t kh = key.Hash();

  FastIbSlot& fast = fast_ib_[size_t(kh) & (kFastIbCacheSize - 1u)];
  StaticIbEntry* entry = (fast.entry && fast.hash == kh && fast.entry->key == key)
                             ? fast.entry
                             : nullptr;
  if (!entry) {
    auto it = static_ibs_.find(key);
    if (it != static_ibs_.end()) {
      entry = &it->second;
      fast.hash = kh;
      fast.entry = entry;
    }
  }

  auto emit_transient = [&]() -> bool {
    const uint32_t elem_size = use_16bit ? 2u : 4u;
    VkDeviceSize ring_off = 0;
    uint8_t* dst = Allocate(std::max(capacity, 1u) * elem_size, elem_size, ring_off);
    if (!dst) {
      return false;
    }
    out.buffer = ring_slots_[current_slot_].buffer;
    if (use_16bit) {
      out.index_type = VK_INDEX_TYPE_UINT16;
      out.first_index = uint32_t(ring_off >> 1);
      out.conv = ConvertGuestIndices16(src, endian, count, prim, reinterpret_cast<uint16_t*>(dst));
    } else {
      out.index_type = VK_INDEX_TYPE_UINT32;
      out.first_index = uint32_t(ring_off >> 2);
      out.conv = ConvertGuestIndices(src, is_32bit, endian, count, prim, restart_enabled,
                                     reset_index, reinterpret_cast<uint32_t*>(dst));
    }
    return true;
  };

  if (entry) {
    if (entry->state == CacheState::kStatic) {
      bool dirty = true;
      if (watcher_ && entry->watched) {
        if (watcher_->IsBlocksCleanFast(guest_phys, raw_bytes, entry->watch_epoch,
                                        entry->checked_epoch) ||
            !watcher_->IsRangeDirty(guest_phys, raw_bytes, entry->watch_epoch,
                                    entry->checked_epoch)) {
          dirty = false;
        }
      }
      if (!dirty) {
        entry->last_used_submission = current_submission_;
        if (entry->last_used_frame != current_frame_) {
          entry->last_used_frame = current_frame_;
          TouchIbLru(*entry);
        }
        out.buffer = static_ib_.buffer;
        out.index_type = entry->index_type;
        out.first_index = entry->first_index;
        out.conv = entry->conv;
        ++static_ib_hits_;
        return true;
      }
      UnlinkIbLru(*entry);
      if (current_frame_ - entry->last_upload_frame <= 10u) {
        if (entry->alloc_size > 0u) {
          ib_deferred_frees_.push_back(
              {entry->last_used_submission, entry->byte_offset, entry->alloc_size});
        }
        entry->state = CacheState::kDynamic;
        entry->dynamic_until_frame = current_frame_ + 120u;
        entry->watched = false;
        entry->byte_offset = 0;
        entry->alloc_size = 0;
        return emit_transient();
      }
      if (entry->alloc_size > 0u) {
        if (entry->last_used_submission <= completed_submission_) {
          ib_free_list_.Free(entry->byte_offset, entry->alloc_size);
        } else {
          ib_deferred_frees_.push_back(
              {entry->last_used_submission, entry->byte_offset, entry->alloc_size});
        }
        entry->byte_offset = 0;
        entry->alloc_size = 0;
      }
      entry->state = CacheState::kCandidate;
      entry->watched = false;
      entry->first_seen_frame = current_frame_;
      return emit_transient();
    }

    if (entry->state == CacheState::kDynamic) {
      if (current_frame_ < entry->dynamic_until_frame) {
        return emit_transient();
      }
      entry->state = CacheState::kCandidate;
      entry->first_seen_frame = current_frame_;
      return emit_transient();
    }

    // CacheState::kCandidate -> promote to static_ib_ once seen untouched on a later frame.
    if (watcher_ && watcher_->is_attached() && current_frame_ > entry->first_seen_frame &&
        raw_bytes <= 8u * 1024u * 1024u && capacity > 0u) {
      const uint32_t elem_size = use_16bit ? 2u : 4u;
      const uint32_t alloc_bytes = AlignUp32(std::max(capacity, 1u) * elem_size, 16u);
      uint32_t ib_off = 0;
      if (ib_free_list_.Alloc(alloc_bytes, 16u, ib_off) ||
          (EvictOldStaticIbFor(alloc_bytes, 16u) &&
           ib_free_list_.Alloc(alloc_bytes, 16u, ib_off))) {
        const uint32_t watch_epoch = watcher_->ArmRange(guest_phys, raw_bytes);
        if (watch_epoch != 0u) {
          uint8_t* dst = static_ib_.mapping + ib_off;
          if (use_16bit) {
            entry->index_type = VK_INDEX_TYPE_UINT16;
            entry->first_index = ib_off >> 1;
            entry->conv =
                ConvertGuestIndices16(src, endian, count, prim, reinterpret_cast<uint16_t*>(dst));
          } else {
            entry->index_type = VK_INDEX_TYPE_UINT32;
            entry->first_index = ib_off >> 2;
            entry->conv = ConvertGuestIndices(src, is_32bit, endian, count, prim, restart_enabled,
                                              reset_index, reinterpret_cast<uint32_t*>(dst));
          }
          MarkDirtyRange(ib_static_dirty_min_, ib_static_dirty_max_, ib_off,
                         uint64_t(entry->conv.host_index_count) * elem_size);
          entry->raw_bytes = raw_bytes;
          entry->byte_offset = ib_off;
          entry->alloc_size = alloc_bytes;
          entry->state = CacheState::kStatic;
          entry->watched = true;
          entry->watch_epoch = watch_epoch;
          entry->checked_epoch = watch_epoch;
          entry->last_upload_frame = current_frame_;
          entry->last_used_frame = current_frame_;
          entry->last_used_submission = current_submission_;
          TouchIbLru(*entry);
          out.buffer = static_ib_.buffer;
          out.index_type = entry->index_type;
          out.first_index = entry->first_index;
          out.conv = entry->conv;
          ++static_ib_uploads_;
          return true;
        }
        ib_free_list_.Free(ib_off, alloc_bytes);
      }
    }
    return emit_transient();
  }

  if (watcher_ && watcher_->is_attached()) {
    if (static_ibs_.size() >= 16384u) {
      for (auto it = static_ibs_.begin(); it != static_ibs_.end();) {
        if (it->second.state != CacheState::kStatic &&
            current_frame_ - it->second.first_seen_frame > 300u) {
          InvalidateFastIbFor(&it->second);
          it = static_ibs_.erase(it);
        } else {
          ++it;
        }
      }
    }
    auto [it, inserted] = static_ibs_.emplace(key, StaticIbEntry{});
    StaticIbEntry& new_e = it->second;
    new_e.key = key;
    new_e.hash = kh;
    new_e.raw_bytes = raw_bytes;
    new_e.state = CacheState::kCandidate;
    new_e.first_seen_frame = current_frame_;
    fast.hash = kh;
    fast.entry = &new_e;
  }
  return emit_transient();
}

bool PrimitiveNeedsHostIndices(xenos::PrimitiveType prim) {
  return prim == xenos::PrimitiveType::kQuadList || prim == xenos::PrimitiveType::kTriangleFan ||
         prim == xenos::PrimitiveType::kLineLoop;
}

uint32_t GetConvertedIndexCapacity(xenos::PrimitiveType prim, uint32_t count) {
  switch (prim) {
    case xenos::PrimitiveType::kQuadList:
      return (count / 4u) * 6u;
    case xenos::PrimitiveType::kTriangleFan:
      return count >= 3u ? (count - 2u) * 3u : 0u;
    case xenos::PrimitiveType::kLineLoop:
      return count > 1u ? count + 1u : 0u;
    default:
      return count;
  }
}

IndexConversionResult ConvertGuestIndices(const uint8_t* src, bool is_32bit, xenos::Endian endian,
                                          uint32_t count, xenos::PrimitiveType prim,
                                          bool restart_enabled, uint32_t restart_index,
                                          uint32_t* dst) {
  IndexConversionResult result;
  const bool restart = restart_enabled && GuestPrimitiveUsesRestart(prim) &&
                       (is_32bit || restart_index <= UINT16_MAX);
  uint32_t min_index = UINT32_MAX, max_index = 0;
  auto load = [&](uint32_t i) -> uint32_t {
    uint32_t v = SwapIndex(ReadRawIndex(src, is_32bit, i), is_32bit, endian);
    v = is_32bit ? (v & 0xFFFFFFu) : v;
    if (!restart || v != restart_index) {
      min_index = std::min(min_index, v);
      max_index = std::max(max_index, v);
    }
    return v;
  };
  auto is_reset = [&](uint32_t guest_index) { return restart && guest_index == restart_index; };
  switch (prim) {
    case xenos::PrimitiveType::kQuadList: {
      const uint32_t quads = count / 4u;
      for (uint32_t q = 0; q < quads; ++q) {
        const uint32_t i0 = load(q * 4u + 0u), i1 = load(q * 4u + 1u), i2 = load(q * 4u + 2u),
                       i3 = load(q * 4u + 3u);
        uint32_t* o = dst + q * 6u;
        o[0] = i0;
        o[1] = i1;
        o[2] = i2;
        o[3] = i0;
        o[4] = i2;
        o[5] = i3;
      }
      result.host_index_count = quads * 6u;
      result.host_prim = xenos::PrimitiveType::kTriangleList;
      break;
    }
    case xenos::PrimitiveType::kTriangleFan: {
      uint32_t out = 0;
      uint32_t run_len = 0;
      uint32_t first = 0;
      uint32_t previous = 0;
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = load(i);
        if (is_reset(v)) {
          result.reset_index_seen = true;
          run_len = 0;
          continue;
        }
        if (run_len == 0) {
          first = v;
        } else if (run_len == 1) {
          previous = v;
        } else {
          dst[out++] = previous;
          dst[out++] = v;
          dst[out++] = first;
          previous = v;
        }
        ++run_len;
      }
      result.host_index_count = out;
      result.host_prim = xenos::PrimitiveType::kTriangleList;
      break;
    }
    case xenos::PrimitiveType::kLineLoop: {
      uint32_t out = 0;
      uint32_t run_len = 0;
      uint32_t first = 0;
      for (uint32_t i = 0; i <= count; ++i) {
        const bool at_end = i == count;
        if (!at_end) {
          const uint32_t v = load(i);
          if (is_reset(v)) {
            result.reset_index_seen = true;
          } else {
            if (run_len == 0) {
              first = v;
            }
            dst[out++] = v;
            ++run_len;
            continue;
          }
        }
        if (run_len > 1) {
          dst[out++] = first;
        } else if (run_len == 1) {
          --out;
        }
        run_len = 0;
      }
      result.host_index_count = out;
      result.host_prim = xenos::PrimitiveType::kLineStrip;
      break;
    }
    case xenos::PrimitiveType::kTriangleStrip:
    case xenos::PrimitiveType::kLineStrip: {
      if (!restart) {
        if (is_32bit) {
          CopyIndicesLinear32<true>(src, endian, count, dst, min_index, max_index);
        } else {
          CopyIndicesLinear32<false>(src, endian, count, dst, min_index, max_index);
        }
        result.host_index_count = count;
        result.host_prim = prim;
        break;
      }
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = load(i);
        if (is_reset(v)) {
          dst[i] = UINT32_MAX;
          result.reset_index_seen = true;
        } else {
          dst[i] = v;
        }
      }
      result.host_index_count = count;
      result.host_prim = prim;
      result.restart = restart;
      break;
    }
    default: {
      if (is_32bit) {
        CopyIndicesLinear32<true>(src, endian, count, dst, min_index, max_index);
      } else {
        CopyIndicesLinear32<false>(src, endian, count, dst, min_index, max_index);
      }
      result.host_index_count = count;
      result.host_prim = prim;
      break;
    }
  }
  result.min_index = min_index;
  result.max_index = max_index;
  return result;
}

IndexConversionResult GenerateAutoIndices(uint32_t count, xenos::PrimitiveType prim,
                                          uint32_t* dst) {
  IndexConversionResult result;
  switch (prim) {
    case xenos::PrimitiveType::kQuadList: {
      const uint32_t quads = count / 4u;
      for (uint32_t q = 0; q < quads; ++q) {
        uint32_t* o = dst + q * 6u;
        const uint32_t b = q * 4u;
        o[0] = b;
        o[1] = b + 1u;
        o[2] = b + 2u;
        o[3] = b;
        o[4] = b + 2u;
        o[5] = b + 3u;
      }
      result.host_index_count = quads * 6u;
      result.host_prim = xenos::PrimitiveType::kTriangleList;
      break;
    }
    case xenos::PrimitiveType::kTriangleFan: {
      for (uint32_t t = 0; t + 2u < count; ++t) {
        dst[t * 3u + 0u] = t + 1u;
        dst[t * 3u + 1u] = t + 2u;
        dst[t * 3u + 2u] = 0u;
      }
      result.host_index_count = count >= 3u ? (count - 2u) * 3u : 0u;
      result.host_prim = xenos::PrimitiveType::kTriangleList;
      break;
    }
    case xenos::PrimitiveType::kLineLoop: {
      if (count > 1u) {
        for (uint32_t i = 0; i < count; ++i) {
          dst[i] = i;
        }
        dst[count] = 0;
        result.host_index_count = count + 1u;
      }
      result.host_prim = xenos::PrimitiveType::kLineStrip;
      break;
    }
    default: {
      for (uint32_t i = 0; i < count; ++i) {
        dst[i] = i;
      }
      result.host_index_count = count;
      result.host_prim = prim;
      break;
    }
  }
  if (count) {
    result.min_index = 0;
    result.max_index = count - 1u;
  }
  return result;
}

}  // namespace ssx::native
