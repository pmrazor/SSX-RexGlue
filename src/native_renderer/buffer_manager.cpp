// ssx - Native Vulkan buffer manager (Milestone M1 part C).

#include "native_renderer/buffer_manager.h"

#include <algorithm>
#include <cstring>

#include <rex/logging.h>
#include <rex/math.h>
#include <rex/ui/vulkan/util.h>

namespace ssx::native {

namespace xenos = rex::graphics::xenos;

BufferManager::~BufferManager() { Shutdown(); }

bool BufferManager::Initialize(const rex::ui::vulkan::VulkanDevice* vulkan_device,
                               uint32_t slot_count, VkDeviceSize slot_size) {
  Shutdown();
  vulkan_device_ = vulkan_device;
  slot_size_ = slot_size;
  slots_.resize(slot_count);
  const auto& dfn = vulkan_device_->functions();
  const VkDevice device = vulkan_device_->device();
  coherent_ = true;
  for (Slot& slot : slots_) {
    if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vulkan_device_, slot_size,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            rex::ui::vulkan::util::MemoryPurpose::kUpload, slot.buffer, slot.memory,
            &slot.memory_type, &slot.memory_size)) {
      REXLOG_ERROR("BufferManager: failed to create {} MiB ring buffer", slot_size >> 20);
      Shutdown();
      return false;
    }
    void* mapping = nullptr;
    if (dfn.vkMapMemory(device, slot.memory, 0, VK_WHOLE_SIZE, 0, &mapping) != VK_SUCCESS) {
      REXLOG_ERROR("BufferManager: vkMapMemory failed");
      Shutdown();
      return false;
    }
    slot.mapping = static_cast<uint8_t*>(mapping);
    if (!(vulkan_device_->memory_types().host_coherent & (uint32_t(1) << slot.memory_type))) {
      coherent_ = false;
    }
  }
  current_slot_ = 0;
  current_offset_ = 0;
  REXLOG_INFO("BufferManager: {} ring slots x {} MiB (coherent={})", slot_count, slot_size >> 20,
              coherent_);
  return true;
}

void BufferManager::Shutdown() {
  if (vulkan_device_) {
    const auto& dfn = vulkan_device_->functions();
    const VkDevice device = vulkan_device_->device();
    for (Slot& slot : slots_) {
      if (slot.mapping) {
        dfn.vkUnmapMemory(device, slot.memory);
        slot.mapping = nullptr;
      }
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, slot.buffer);
      rex::ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, slot.memory);
    }
  }
  slots_.clear();
  dedup_.clear();
}

void BufferManager::BeginSlot(uint32_t slot) {
  current_slot_ = slot;
  current_offset_ = 0;
  top_offset_ = slot_size_ > kTailReserve ? slot_size_ - kTailReserve : 0;
  dedup_.clear();
  dedup_generation_ = write_generation_.load(std::memory_order_relaxed);
}

void BufferManager::FlushSlot() {
  if (coherent_ || slots_.empty()) {
    return;
  }
  const Slot& slot = slots_[current_slot_];
  if (top_offset_ < slot_size_ - kTailReserve) {
    // Top allocations are in use: flush the whole slot.
    rex::ui::vulkan::util::FlushMappedMemoryRange(vulkan_device_, slot.memory, slot.memory_type,
                                                  0, slot.memory_size);
  } else if (current_offset_ != 0) {
    rex::ui::vulkan::util::FlushMappedMemoryRange(vulkan_device_, slot.memory, slot.memory_type,
                                                  0, slot.memory_size, current_offset_);
  }
}

uint8_t* BufferManager::Allocate(VkDeviceSize size, VkDeviceSize alignment,
                                 VkDeviceSize& offset_out) {
  if (slots_.empty()) {
    return nullptr;
  }
  alignment = std::max<VkDeviceSize>(alignment, 4);
  const VkDeviceSize offset = (current_offset_ + alignment - 1) / alignment * alignment;
  if (offset + size > top_offset_) {
    return nullptr;
  }
  current_offset_ = offset + size;
  high_watermark_ =
      std::max(high_watermark_, current_offset_ + (slot_size_ - kTailReserve - top_offset_));
  offset_out = offset;
  return slots_[current_slot_].mapping + offset;
}

uint8_t* BufferManager::AllocateTop(VkDeviceSize size, VkDeviceSize alignment,
                                    VkDeviceSize& offset_out) {
  if (slots_.empty()) {
    return nullptr;
  }
  alignment = std::max<VkDeviceSize>(alignment, 4);
  if (size > top_offset_) {
    return nullptr;
  }
  const VkDeviceSize offset = (top_offset_ - size) / alignment * alignment;
  if (offset < current_offset_) {
    return nullptr;
  }
  top_offset_ = offset;
  high_watermark_ =
      std::max(high_watermark_, current_offset_ + (slot_size_ - kTailReserve - top_offset_));
  offset_out = offset;
  return slots_[current_slot_].mapping + offset;
}

bool BufferManager::UploadGuestPhysical(const uint8_t* host_src, uint32_t guest_phys,
                                        uint32_t size_bytes, VkDeviceSize& offset_out) {
  if (dedup_generation_ != write_generation_.load(std::memory_order_relaxed)) {
    dedup_.clear();
    dedup_generation_ = write_generation_.load(std::memory_order_relaxed);
  }
  // Small buffers are typically dynamic (Scaleform / particle rings written
  // without locks), so only large ranges are de-duplicated.
  constexpr uint32_t kDedupMinBytes = 64u * 1024u;
  const uint64_t key = (uint64_t(guest_phys) << 32) | size_bytes;
  if (size_bytes >= kDedupMinBytes) {
    if (auto it = dedup_.find(key); it != dedup_.end()) {
      offset_out = it->second;
      ++dedup_hits_total_;
      return true;
    }
  }
  uint8_t* dst = Allocate(size_bytes, 256, offset_out);
  if (!dst) {
    return false;
  }
  std::memcpy(dst, host_src, size_bytes);
  bytes_uploaded_total_ += size_bytes;
  if (size_bytes >= kDedupMinBytes) {
    dedup_.emplace(key, offset_out);
  }
  return true;
}

bool BufferManager::UploadGuestRange(const uint8_t* host_buffer, uint32_t guest_phys,
                                     uint32_t start, uint32_t end,
                                     VkDeviceSize& base_offset_out) {
  if (dedup_generation_ != write_generation_.load(std::memory_order_relaxed)) {
    dedup_.clear();
    dedup_generation_ = write_generation_.load(std::memory_order_relaxed);
  }
  start &= ~3u;
  // Where a copy of [start, end) would land; if that is below `start`, copy from 0.
  uint32_t copy_start = start;
  if (top_offset_ < VkDeviceSize(end - start) ||
      ((top_offset_ - (end - start)) & ~VkDeviceSize(255u)) < start) {
    copy_start = 0;
  }
  const uint32_t size = end - copy_start;
  constexpr uint32_t kDedupMinBytes = 64u * 1024u;
  const uint64_t key = (uint64_t(guest_phys + copy_start) << 32) | size;
  if (size >= kDedupMinBytes) {
    if (auto it = dedup_.find(key); it != dedup_.end() && it->second >= copy_start) {
      base_offset_out = it->second - copy_start;
      ++dedup_hits_total_;
      return true;
    }
  }
  VkDeviceSize offset = 0;
  uint8_t* dst = AllocateTop(size, 256, offset);
  if (!dst || offset < copy_start) {
    return false;
  }
  std::memcpy(dst, host_buffer + copy_start, size);
  bytes_uploaded_total_ += size;
  if (size >= kDedupMinBytes) {
    dedup_[key] = offset;
  }
  base_offset_out = offset - copy_start;
  return true;
}

// ---------------------------------------------------------------------------
// Index conversion
// ---------------------------------------------------------------------------

namespace {

inline uint32_t SwapIndex(uint32_t v, bool is_32bit, xenos::Endian endian) {
  if (!is_32bit) {
    // 16-bit indices: any byte-swapping mode swaps the two bytes (8in32 on a
    // 16-bit stream is treated as 8in16, matching the SDK command processor).
    if (endian == xenos::Endian::k8in16 || endian == xenos::Endian::k8in32) {
      v = ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu);
    }
    return v;
  }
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

inline uint32_t ReadRawIndex(const uint8_t* src, bool is_32bit, uint32_t i) {
  if (is_32bit) {
    uint32_t v;
    std::memcpy(&v, src + size_t(i) * 4u, 4);
    return v;
  }
  uint16_t v;
  std::memcpy(&v, src + size_t(i) * 2u, 2);
  return v;
}

// Guest primitive types for which the Xenos GPU applies
// VGT_MULTI_PRIM_IB_RESET_INDX. The SDK primitive processor enables primitive
// reset only for these; list topologies are explicitly excluded because Vulkan
// disallows primitive restart for lists.
bool GuestPrimitiveUsesRestart(xenos::PrimitiveType prim) {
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

// Straight index copy (no restart handling) specialized per index size / swap mode so the
// compiler can vectorize the swap and the min / max reduction.
template <bool kIs32Bit, xenos::Endian kEndian>
void CopyIndicesLinear(const uint8_t* src, uint32_t count, uint32_t* dst, uint32_t& min_out,
                       uint32_t& max_out) {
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
void CopyIndicesLinear(const uint8_t* src, xenos::Endian endian, uint32_t count, uint32_t* dst,
                       uint32_t& min_out, uint32_t& max_out) {
  switch (endian) {
    case xenos::Endian::k8in16:
      CopyIndicesLinear<kIs32Bit, xenos::Endian::k8in16>(src, count, dst, min_out, max_out);
      break;
    case xenos::Endian::k8in32:
      CopyIndicesLinear<kIs32Bit, xenos::Endian::k8in32>(src, count, dst, min_out, max_out);
      break;
    case xenos::Endian::k16in32:
      CopyIndicesLinear<kIs32Bit, xenos::Endian::k16in32>(src, count, dst, min_out, max_out);
      break;
    default:
      CopyIndicesLinear<kIs32Bit, xenos::Endian::kNone>(src, count, dst, min_out, max_out);
      break;
  }
}

}  // namespace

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
  // Match the SDK primitive processor: primitive reset exists only for
  // strips/fans/loops, and for 16-bit indices a reset index above 0xFFFF can't
  // be stored in the index buffer, so it's treated as disabled (e.g. a reset
  // value of 0xFFFFFF must not turn 0xFFFF vertex indices into restarts).
  const bool restart = restart_enabled && GuestPrimitiveUsesRestart(prim) &&
                       (is_32bit || restart_index <= UINT16_MAX);
  // The 360's GPU only uses the low 24 bits of a 32-bit index. `restart_index`
  // is compared in guest numeric order, like the SDK does after its GpuSwap.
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
      // Lists never use primitive reset (the SDK doesn't enable it for quad
      // lists either), so indices are passed through unchanged.
      const uint32_t quads = count / 4u;
      for (uint32_t q = 0; q < quads; ++q) {
        const uint32_t i0 = load(q * 4u + 0u), i1 = load(q * 4u + 1u), i2 = load(q * 4u + 2u),
                       i3 = load(q * 4u + 3u);
        uint32_t* o = dst + q * 6u;
        o[0] = i0; o[1] = i1; o[2] = i2;
        o[3] = i0; o[4] = i2; o[5] = i3;
      }
      result.host_index_count = quads * 6u;
      result.host_prim = xenos::PrimitiveType::kTriangleList;
      break;
    }
    case xenos::PrimitiveType::kTriangleFan: {
      // Split into runs at the reset index like the SDK primitive processor
      // (GetMultiPrimitiveHostIndexCountAndRanges + TriangleFanToList) and emit
      // each fan in the SDK's (v1, v2, v0) order.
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
      // Split at the reset index like the SDK (LineLoopToStrip per range); the
      // host line strip itself doesn't need primitive restart.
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
        // Reset index or end of the indices: close the current loop run.
        if (run_len > 1) {
          dst[out++] = first;
        } else if (run_len == 1) {
          // A single vertex draws no lines (GetLineLoopStripIndexCount).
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
          CopyIndicesLinear<true>(src, endian, count, dst, min_index, max_index);
        } else {
          CopyIndicesLinear<false>(src, endian, count, dst, min_index, max_index);
        }
        result.host_index_count = count;
        result.host_prim = prim;
        break;
      }
      // Host strips can use Vulkan primitive restart (UINT32_MAX for 32-bit
      // host indices) instead of splitting the draw.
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
      // List topologies (point/line/triangle lists): pass the indices through
      // unchanged, primitive restart must stay disabled for lists.
      if (is_32bit) {
        CopyIndicesLinear<true>(src, endian, count, dst, min_index, max_index);
      } else {
        CopyIndicesLinear<false>(src, endian, count, dst, min_index, max_index);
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
        o[0] = b; o[1] = b + 1u; o[2] = b + 2u;
        o[3] = b; o[4] = b + 2u; o[5] = b + 3u;
      }
      result.host_index_count = quads * 6u;
      result.host_prim = xenos::PrimitiveType::kTriangleList;
      break;
    }
    case xenos::PrimitiveType::kTriangleFan: {
      // Match the SDK's builtin fan->list index buffer: (v1, v2, v0).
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
      // To match the SDK's GetLineLoopStripIndexCount: 1 vertex draws nothing.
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
