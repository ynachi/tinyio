#pragma once

#include <sys/uio.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "tinyio/check.hpp"
#include "tinyio/error.hpp"

namespace tinyio {

class FixedBufferPool;

struct ConstFixedRegion {
    const std::byte* data = nullptr;
    uint32_t size = 0;
    uint16_t buf_index = 0;

    [[nodiscard]] std::span<const std::byte> Span() const noexcept { return {data, size}; }
};
static_assert(sizeof(ConstFixedRegion) == 16);

struct FixedRegion {
    std::byte* data = nullptr;
    uint32_t size = 0;
    uint16_t buf_index = 0;

    [[nodiscard]] std::span<std::byte> Span() noexcept { return {data, size}; }
    [[nodiscard]] std::span<const std::byte> Span() const noexcept { return {data, size}; }

    // NOLINTNEXTLINE(google-explicit-constructor)
    [[nodiscard]] constexpr operator ConstFixedRegion() const noexcept {
        return {.data = data, .size = size, .buf_index = buf_index};
    }
};
static_assert(sizeof(FixedRegion) == 16);

/// @brief Exclusive move-only RAII lease on one slot of a FixedBufferPool.
class FixedBuffer {
public:
    FixedBuffer() noexcept = default;
    FixedBuffer(const FixedBuffer&) = delete;
    FixedBuffer& operator=(const FixedBuffer&) = delete;

    FixedBuffer(FixedBuffer&& other) noexcept
        : pool_(std::exchange(other.pool_, nullptr)),
          data_(std::exchange(other.data_, nullptr)),
          size_(std::exchange(other.size_, 0)),
          ordinal_(std::exchange(other.ordinal_, 0)) {}

    FixedBuffer& operator=(FixedBuffer&& other) noexcept {
        if (this != &other) {
            Release();
            pool_ = std::exchange(other.pool_, nullptr);
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0);
            ordinal_ = std::exchange(other.ordinal_, 0);
        }
        return *this;
    }

    ~FixedBuffer() noexcept { Release(); }

    void Release() noexcept;

    [[nodiscard]] explicit operator bool() const noexcept { return pool_ != nullptr; }

    [[nodiscard]] std::span<std::byte> Span() noexcept { return {data_, size_}; }
    [[nodiscard]] std::span<const std::byte> Span() const noexcept { return {data_, size_}; }

    template <typename Self>
    [[nodiscard]] auto Slice(this Self&& self, const size_t off, const size_t n) noexcept {
        self.ValidateSlice(off, n);
        using Region = std::conditional_t<std::is_const_v<std::remove_reference_t<Self>>,
                                          ConstFixedRegion, FixedRegion>;
        return Region{
            .data = self.data_ + off,
            .size = static_cast<uint32_t>(n),
            .buf_index = self.Index(),
        };
    }

    // NOLINTNEXTLINE(google-explicit-constructor)
    [[nodiscard]] operator FixedRegion() noexcept { return Slice(0, size_); }
    // NOLINTNEXTLINE(google-explicit-constructor)
    [[nodiscard]] operator ConstFixedRegion() const noexcept { return Slice(0, size_); }

private:
    friend class FixedBufferPool;

    [[nodiscard]] uint16_t Index() const noexcept;

    void ValidateSlice(const size_t off, const size_t n) const noexcept {
        TINYIO_CHECK(pool_ != nullptr) << "FixedBuffer::Slice on an empty lease";
        TINYIO_CHECK(off <= size_ && n > 0 && n <= size_ - off)
            << "FixedBuffer::Slice: [" << off << ", " << off << "+" << n << ") outside slot of "
            << size_;
    }

    FixedBuffer(FixedBufferPool* pool, std::byte* data, size_t size, uint32_t ordinal) noexcept
        : pool_(pool), data_(data), size_(size), ordinal_(ordinal) {}

    FixedBufferPool* pool_ = nullptr;
    std::byte* data_ = nullptr;
    size_t size_ = 0;
    uint32_t ordinal_ = 0;
};

/// @brief Fixed-size buffer pool carved from a 2 MiB-aligned THP mapping.
///
/// Lifetime: declare FixedBufferPool BEFORE IO so ~IO() cancels & drains all
/// in-flight DMA and unregisters buffers before ~FixedBufferPool() munmaps.
///
/// @code
///   FixedBufferPool pool(4096, 512);  // constructed 1st -> destroyed LAST
///   IO io(0, IoOptions{});            // ~IO() drains & unregisters before ~pool
///   std::vector<iovec> iovs;
///   pool.AppendRegions(iovs);
///   TRY_VOID(io.RegisterBuffers(iovs));
/// @endcode
class FixedBufferPool {
public:
    static constexpr size_t k_one_gib = 1ULL << 30U;                // 1,073,741,824 bytes
    static constexpr size_t k_huge_page_size = 2ULL * 1024 * 1024;  // 2 MiB THP alignment
    static constexpr size_t k_page_size = 4096;                     // 4 KiB page size

    FixedBufferPool(size_t slot_size, uint32_t slots);
    ~FixedBufferPool() noexcept;

    FixedBufferPool(const FixedBufferPool&) = delete;
    FixedBufferPool& operator=(const FixedBufferPool&) = delete;
    FixedBufferPool(FixedBufferPool&&) = delete;
    FixedBufferPool& operator=(FixedBufferPool&&) = delete;

    [[nodiscard]] Result<FixedBuffer> Take() noexcept;

    uint16_t AppendRegions(std::vector<iovec>& table);

    [[nodiscard]] size_t SlotSize() const noexcept { return slot_size_; }
    [[nodiscard]] uint32_t Capacity() const noexcept { return slots_; }
    [[nodiscard]] uint32_t Available() const noexcept {
        return static_cast<uint32_t>(free_slots_.size());
    }

private:
    friend class FixedBuffer;

    [[nodiscard]] uint16_t RegistrationIndex(const std::byte* ptr) const noexcept {
        TINYIO_CHECK(ptr >= base_ && ptr < base_ + total_bytes_)
            << "RegistrationIndex on a pointer outside the pool mapping";
        const auto offset = static_cast<size_t>(ptr - base_);
        const size_t index = static_cast<size_t>(first_index_) + (offset >> 30U);
        TINYIO_CHECK(index <= 65535) << "registered buffer index overflows the SQE buf_index field";
        return static_cast<uint16_t>(index);
    }

    void Release(uint32_t ordinal) noexcept;

    [[nodiscard]] FixedBuffer MakeLease(uint32_t ordinal) noexcept {
        return FixedBuffer{this, base_ + static_cast<size_t>(ordinal) * slot_size_, slot_size_,
                           ordinal};
    }

    std::byte* base_ = nullptr;
    size_t slot_size_ = 0;
    uint32_t slots_ = 0;
    size_t total_bytes_ = 0;
    size_t allocated_bytes_ = 0;
    uint16_t first_index_ = 0;
    std::vector<uint32_t> free_slots_;
};

}  // namespace tinyio
