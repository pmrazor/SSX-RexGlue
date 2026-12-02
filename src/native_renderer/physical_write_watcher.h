#pragma once

#include <rex/system/xmemory.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace ssx::native {

// Shared 2-level physical memory write-watch tracker for guest CPU writes to
// cached textures, static vertex buffers, and static index buffers.
//
// Registers a single PhysicalMemoryInvalidationCallback on rex::memory::Memory.
// On a guest write fault to a watched 64 KiB block, OnPhysicalWrite updates a
// 4 KiB fine page table (512 KiB total for 512 MiB physical RAM) and a 256 KiB
// coarse block table (8 KiB total), then publishes write_epoch_ with release
// semantics so draw-thread checks are lock-free.
class PhysicalWriteWatcher {
 public:
  static constexpr uint32_t kPhysicalMemBytes = 0x20000000u;  // 512 MiB
  static constexpr uint32_t kPageShift = 12u;                 // 4 KiB
  static constexpr uint32_t kPageSize = 1u << kPageShift;
  static constexpr uint32_t kPageMask = kPageSize - 1u;
  static constexpr uint32_t kPageCount = kPhysicalMemBytes >> kPageShift;  // 131072
  static constexpr uint32_t kBlockShift = 18u;                             // 256 KiB (64 pages)
  static constexpr uint32_t kBlockCount = kPhysicalMemBytes >> kBlockShift;  // 2048

  PhysicalWriteWatcher() = default;
  ~PhysicalWriteWatcher() { Detach(); }

  PhysicalWriteWatcher(const PhysicalWriteWatcher&) = delete;
  PhysicalWriteWatcher& operator=(const PhysicalWriteWatcher&) = delete;

  void Attach(rex::memory::Memory* memory) {
    if (memory_ == memory && invalidation_handle_) {
      return;
    }
    Detach();
    memory_ = memory;
    if (!memory_) {
      return;
    }
    if (!page_epoch_) {
      page_epoch_ = std::make_unique<std::atomic<uint32_t>[]>(kPageCount);
      for (uint32_t i = 0; i < kPageCount; ++i) {
        page_epoch_[i].store(0u, std::memory_order_relaxed);
      }
      for (auto& b : block_epoch_) {
        b.store(0u, std::memory_order_relaxed);
      }
      write_epoch_.store(1u, std::memory_order_relaxed);
      next_epoch_ = 2u;
    }
    invalidation_handle_ =
        memory_->RegisterPhysicalMemoryInvalidationCallback(&MemoryInvalidationThunk, this);
  }

  void Detach() {
    if (memory_ && invalidation_handle_) {
      memory_->UnregisterPhysicalMemoryInvalidationCallback(invalidation_handle_);
      invalidation_handle_ = nullptr;
    }
    memory_ = nullptr;
  }

  bool is_attached() const noexcept { return invalidation_handle_ != nullptr && memory_ != nullptr; }
  rex::memory::Memory* memory() const noexcept { return memory_; }
  uint32_t current_epoch() const noexcept { return write_epoch_.load(std::memory_order_acquire); }

  // Snapshots write_epoch_ before enabling physical memory access callbacks on
  // [phys_start, phys_start + bytes). Any write after callbacks are enabled will
  // either fault and bump write_epoch_ > returned epoch, or happened before the
  // subsequent guest-memory copy.
  uint32_t ArmRange(uint32_t phys_start, uint32_t bytes) noexcept {
    if (!invalidation_handle_ || !memory_ || bytes == 0u || phys_start >= kPhysicalMemBytes) {
      return 0u;
    }
    const uint32_t watch_epoch = write_epoch_.load(std::memory_order_acquire);
    const uint32_t page_phys = phys_start & ~kPageMask;
    const uint32_t end =
        uint32_t(std::min<uint64_t>(uint64_t(phys_start) + bytes, kPhysicalMemBytes));
    const uint32_t aligned_len = ((end - page_phys) + kPageMask) & ~kPageMask;
    if (aligned_len > 0u) {
      memory_->EnablePhysicalMemoryAccessCallbacks(page_phys, aligned_len, true, false);
    }
    return watch_epoch;
  }

  void ArmPageRange(uint32_t first_page, uint32_t bytes) noexcept {
    if (first_page == 0u || bytes == 0u) {
      return;
    }
    const uint32_t phys = first_page << kPageShift;
    if (!invalidation_handle_ || !memory_ || phys >= kPhysicalMemBytes) {
      return;
    }
    const uint32_t max_len = kPhysicalMemBytes - phys;
    const uint32_t len = std::min(bytes, max_len);
    const uint32_t aligned_len = (len + kPageMask) & ~kPageMask;
    if (aligned_len > 0u) {
      memory_->EnablePhysicalMemoryAccessCallbacks(phys, aligned_len, true, false);
    }
  }

  // Lock-free coarse check for a byte range [phys_start, phys_end_incl].
  // Returns true if definitely clean (and advances checked_epoch_io).
  bool IsBlocksCleanFast(uint32_t phys_start, uint32_t bytes, uint32_t watch_epoch,
                         uint32_t& checked_epoch_io) const noexcept {
    const uint32_t global_snap = write_epoch_.load(std::memory_order_acquire);
    if (global_snap == checked_epoch_io) {
      return true;
    }
    if (!page_epoch_ || bytes == 0u || phys_start >= kPhysicalMemBytes) {
      return false;
    }
    const uint32_t end =
        uint32_t(std::min<uint64_t>(uint64_t(phys_start) + bytes, kPhysicalMemBytes));
    const uint32_t first_block = phys_start >> kBlockShift;
    const uint32_t last_block = (end - 1u) >> kBlockShift;
    for (uint32_t b = first_block; b <= last_block; ++b) {
      if (block_epoch_[b].load(std::memory_order_relaxed) > watch_epoch) {
        return false;
      }
    }
    checked_epoch_io = global_snap;
    return true;
  }

  // Full 2-level dirty check for [phys_start, phys_start + bytes).
  // Returns true if any covered page was written after watch_epoch.
  // Advances checked_epoch_io when clean (using global_snap captured BEFORE scanning).
  bool IsRangeDirty(uint32_t phys_start, uint32_t bytes, uint32_t watch_epoch,
                    uint32_t& checked_epoch_io) const noexcept {
    const uint32_t global_snap = write_epoch_.load(std::memory_order_acquire);
    if (global_snap == checked_epoch_io) {
      return false;
    }
    if (!page_epoch_ || bytes == 0u || phys_start >= kPhysicalMemBytes) {
      return false;
    }
    const uint32_t end =
        uint32_t(std::min<uint64_t>(uint64_t(phys_start) + bytes, kPhysicalMemBytes));
    const uint32_t first_block = phys_start >> kBlockShift;
    const uint32_t last_block = (end - 1u) >> kBlockShift;
    bool block_hit = false;
    for (uint32_t b = first_block; b <= last_block; ++b) {
      if (block_epoch_[b].load(std::memory_order_relaxed) > watch_epoch) {
        block_hit = true;
        break;
      }
    }
    if (!block_hit) {
      checked_epoch_io = global_snap;
      return false;
    }
    const uint32_t first_page = phys_start >> kPageShift;
    const uint32_t last_page = (end - 1u) >> kPageShift;
    for (uint32_t p = first_page; p <= last_page; ++p) {
      if (page_epoch_[p].load(std::memory_order_relaxed) > watch_epoch) {
        return true;
      }
    }
    checked_epoch_io = global_snap;
    return false;
  }

  // Coarse-only lock-free clean check over up to two physical ranges (used on
  // TextureManager::fast_resolve_ hits). Returns true if no covered 256 KiB block
  // has been written since watch_epoch, advancing checked_epoch_io when clean.
  bool IsPageRangesCleanFast(uint32_t base_page, uint32_t base_bytes, uint32_t mip_page,
                             uint32_t mip_bytes, uint32_t watch_epoch,
                             uint32_t& checked_epoch_io) const noexcept {
    const uint32_t global_snap = write_epoch_.load(std::memory_order_acquire);
    if (global_snap == checked_epoch_io) {
      return true;
    }
    if (!page_epoch_) {
      return false;
    }
    const auto check_blocks = [&](uint32_t page, uint32_t bytes) {
      if (page == 0u || bytes == 0u || (page << kPageShift) >= kPhysicalMemBytes) {
        return true;
      }
      const uint32_t last =
          std::min<uint32_t>(page + ((bytes - 1u) >> kPageShift), kPageCount - 1u);
      const uint32_t first_block = page >> (kBlockShift - kPageShift);
      const uint32_t last_block = last >> (kBlockShift - kPageShift);
      for (uint32_t b = first_block; b <= last_block; ++b) {
        if (block_epoch_[b].load(std::memory_order_relaxed) > watch_epoch) {
          return false;
        }
      }
      return true;
    };
    if (!check_blocks(base_page, base_bytes) || !check_blocks(mip_page, mip_bytes)) {
      return false;
    }
    checked_epoch_io = global_snap;
    return true;
  }

  // Page-granular check over up to two physical ranges (used by textures with base + mips).
  // Records diagnostics in dirty_*_out if provided and dirty.
  bool IsPageRangesDirty(uint32_t base_page, uint32_t base_bytes, uint32_t mip_page,
                         uint32_t mip_bytes, uint32_t watch_epoch, uint32_t& checked_epoch_io,
                         uint32_t* dirty_first_page_out = nullptr,
                         uint32_t* dirty_last_page_out = nullptr,
                         uint32_t* dirty_count_out = nullptr,
                         bool* dirty_is_mips_out = nullptr) const noexcept {
    const uint32_t global_snap = write_epoch_.load(std::memory_order_acquire);
    if (global_snap == checked_epoch_io) {
      return false;
    }
    if (!page_epoch_) {
      return false;
    }
    stat_scans_.fetch_add(1u, std::memory_order_relaxed);
    if (dirty_first_page_out) *dirty_first_page_out = UINT32_MAX;
    if (dirty_last_page_out) *dirty_last_page_out = UINT32_MAX;
    if (dirty_count_out) *dirty_count_out = 0u;
    if (dirty_is_mips_out) *dirty_is_mips_out = false;

    const auto scan = [&](uint32_t page, uint32_t bytes, bool is_mips) {
      if (page == 0u || bytes == 0u || (page << kPageShift) >= kPhysicalMemBytes) {
        return false;
      }
      const uint32_t last =
          std::min<uint32_t>(page + ((bytes - 1u) >> kPageShift), kPageCount - 1u);
      const uint32_t first_block = page >> (kBlockShift - kPageShift);
      const uint32_t last_block = last >> (kBlockShift - kPageShift);
      bool block_hit = false;
      for (uint32_t b = first_block; b <= last_block; ++b) {
        if (block_epoch_[b].load(std::memory_order_relaxed) > watch_epoch) {
          block_hit = true;
          break;
        }
      }
      if (!block_hit) {
        return false;
      }
      bool dirty = false;
      for (uint32_t p = page; p <= last; ++p) {
        if (page_epoch_[p].load(std::memory_order_relaxed) > watch_epoch) {
          dirty = true;
          if (!dirty_count_out) {
            return true;
          }
          if (*dirty_first_page_out == UINT32_MAX) {
            *dirty_first_page_out = p;
            *dirty_is_mips_out = is_mips;
          }
          *dirty_last_page_out = p;
          ++(*dirty_count_out);
        }
      }
      return dirty;
    };

    const bool base_dirty = scan(base_page, base_bytes, false);
    const bool mips_dirty = scan(mip_page, mip_bytes, true);
    if (base_dirty || mips_dirty) {
      return true;
    }
    checked_epoch_io = global_snap;
    return false;
  }

  uint64_t stat_callbacks() const noexcept { return stat_callbacks_.load(std::memory_order_relaxed); }
  uint64_t stat_callback_pages() const noexcept {
    return stat_callback_pages_.load(std::memory_order_relaxed);
  }
  uint64_t stat_scans() const noexcept { return stat_scans_.load(std::memory_order_relaxed); }

 private:
  static std::pair<uint32_t, uint32_t> MemoryInvalidationThunk(void* context, uint32_t start,
                                                               uint32_t length, bool exact_range) {
    // Unwatch (and treat as written) the touched pages, widened to 64 KiB blocks unless the
    // exact range is required: CPU code rewriting a dynamic buffer touches many pages per
    // frame, and one fault per 4 KiB page is expensive. Guest physical allocations are
    // 64 KiB aligned. Cached entries re-arm themselves when next used.
    const uint32_t align = exact_range ? kPageMask : 0xFFFFu;
    const uint32_t first = start & ~align;
    const uint32_t last_excl = uint32_t(std::min<uint64_t>(
        (uint64_t(start) + length + align) & ~uint64_t(align), kPhysicalMemBytes));
    if (first >= kPhysicalMemBytes || last_excl <= first) {
      return {0u, 0u};
    }
    static_cast<PhysicalWriteWatcher*>(context)->OnPhysicalWrite(first, last_excl - first);
    return {first, last_excl - first};
  }

  void OnPhysicalWrite(uint32_t start, uint32_t length) {
    if (length == 0u || start >= kPhysicalMemBytes) {
      return;
    }
    const uint32_t end = uint32_t(std::min<uint64_t>(uint64_t(start) + length, kPhysicalMemBytes));
    const uint32_t first_page = start >> kPageShift;
    const uint32_t last_page = (end - 1u) >> kPageShift;
    const uint32_t first_block = start >> kBlockShift;
    const uint32_t last_block = (end - 1u) >> kBlockShift;
    {
      std::lock_guard lock(write_mutex_);
      const uint32_t epoch = next_epoch_++;
      for (uint32_t p = first_page; p <= last_page; ++p) {
        page_epoch_[p].store(epoch, std::memory_order_relaxed);
      }
      for (uint32_t b = first_block; b <= last_block; ++b) {
        block_epoch_[b].store(epoch, std::memory_order_relaxed);
      }
      write_epoch_.store(epoch, std::memory_order_release);
    }
    stat_callbacks_.fetch_add(1u, std::memory_order_relaxed);
    stat_callback_pages_.fetch_add(last_page - first_page + 1u, std::memory_order_relaxed);
  }

  rex::memory::Memory* memory_ = nullptr;
  void* invalidation_handle_ = nullptr;
  std::unique_ptr<std::atomic<uint32_t>[]> page_epoch_;
  std::array<std::atomic<uint32_t>, kBlockCount> block_epoch_{};
  std::atomic<uint32_t> write_epoch_{1u};
  std::mutex write_mutex_;
  uint32_t next_epoch_ = 2u;

  std::atomic<uint64_t> stat_callbacks_{0};
  std::atomic<uint64_t> stat_callback_pages_{0};
  mutable std::atomic<uint64_t> stat_scans_{0};
};

}  // namespace ssx::native
