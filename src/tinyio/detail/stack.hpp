#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "tinyio/error.hpp"

namespace tinyio::detail::stack {

struct Stack {
    void* mapping = nullptr;
    std::size_t mapping_size = 0;
    std::byte* low = nullptr;
    std::byte* high = nullptr;
    std::size_t usable_size = 0;
    unsigned valgrind_id = 0;
    void* owner_slab = nullptr;
};

[[nodiscard]] Result<Stack> AllocateStack(std::size_t usable_size, std::size_t guard_size) noexcept;
void ReleaseStack(Stack& stack) noexcept;

/// \brief Slab-backed fiber stack allocator built on MADV_GUARD_INSTALL.
///
/// Allocates large MAP_NORESERVE | MADV_NOHUGEPAGE slabs (one VMA per slab)
/// and installs hardware SIGSEGV guard pages lazily in batches via
/// process_madvise(self, ..., MADV_GUARD_INSTALL), avoiding VMA splitting
/// completely. Needs Linux 6.18+ when @p guard_size is non-zero (stack.cc
/// explains why 6.15 and 6.16 do not work). Optionally reserves
/// @p header_size bytes above stack.high, on top of the usable stack, for
/// an embedded Fiber control block.
///
/// Single-threaded: owner-thread only.
class StackArena {
public:
    /// True when an arena with these sizes can be built without its size
    /// arithmetic overflowing. Check user-supplied sizes with this before
    /// constructing an arena: the constructor aborts on sizes that fail it.
    [[nodiscard]] static bool SizesValid(std::size_t usable_size, std::size_t guard_size,
                                         std::size_t header_size) noexcept;

    /// Every stack it hands out has at least @p usable_size usable bytes.
    StackArena(std::size_t usable_size, std::size_t guard_size,
               std::size_t header_size = 0) noexcept;
    ~StackArena() noexcept;

    StackArena(const StackArena&) = delete;
    StackArena& operator=(const StackArena&) = delete;
    StackArena(StackArena&&) = delete;
    StackArena& operator=(StackArena&&) = delete;

    [[nodiscard]] Result<Stack> Allocate() noexcept;
    void Deallocate(Stack& stack) noexcept;

    [[nodiscard]] std::size_t UsableSize() const noexcept { return usable_size_; }
    [[nodiscard]] std::size_t UsableAllocSize() const noexcept { return usable_alloc_; }
    [[nodiscard]] std::size_t GuardSize() const noexcept { return guard_size_; }
    [[nodiscard]] std::size_t SlotStride() const noexcept { return slot_stride_; }
    [[nodiscard]] std::size_t SlabCount() const noexcept { return slabs_.size(); }
    [[nodiscard]] std::size_t ActiveSlots() const noexcept { return active_slots_; }

    /// Normalizes a requested usable stack size to the page-aligned per-slot
    /// allocation (usable stack plus header) used when selecting a matching
    /// arena. @p usable_size must pass SizesValid().
    [[nodiscard]] std::size_t NormalizeUsableAlloc(std::size_t usable_size) const noexcept;

private:
    struct Slab;

    [[nodiscard]] Result<Slab*> AddSlab() noexcept;
    [[nodiscard]] Result<void> ArmNextChunk(Slab& slab) noexcept;
    void LinkAvailable(Slab* slab) noexcept;
    void UnlinkAvailable(Slab* slab) noexcept;
    void DestroySlab(Slab* slab) noexcept;

    std::size_t page_size_ = 4096;
    std::size_t header_size_ = 0;
    std::size_t guard_size_ = 0;
    std::size_t usable_alloc_ = 0;
    std::size_t usable_size_ = 0;
    std::size_t slot_stride_ = 0;
    std::size_t slots_per_slab_ = 0;

    std::vector<std::unique_ptr<Slab>> slabs_;
    Slab* avail_head_ = nullptr;
    Slab* avail_tail_ = nullptr;
    std::size_t empty_slabs_ = 0;
    std::size_t active_slots_ = 0;
};

}  // namespace tinyio::detail::stack
