#pragma once
// Fixed buffers: one 2 MiB-aligned mapping cut into predefined power-of-two size
// classes (largest first) and registered once with io_uring at Runtime startup.
//
// Like StackArena, BufferArena only owns the memory; which slots are free is the
// Runtime's business.

#include <sys/uio.h>

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace tinyio::next {

class Runtime;

enum class SizeClass : std::uint8_t {
    K4 = 0,
    K16 = 1,
    K64 = 2,
    K256 = 3,
    M1 = 4,
};

inline constexpr std::array<std::uint32_t, 5> k_class_sizes = {
    4U << 10,    //   4 KiB
    16U << 10,   //  16 KiB
    64U << 10,   //  64 KiB
    256U << 10,  // 256 KiB
    1U << 20,    //   1 MiB
};

inline constexpr std::size_t k_num_classes = k_class_sizes.size();

inline constexpr std::array<std::uint32_t, k_num_classes> k_class_shifts = {
    static_cast<std::uint32_t>(std::countr_zero(k_class_sizes[0])),
    static_cast<std::uint32_t>(std::countr_zero(k_class_sizes[1])),
    static_cast<std::uint32_t>(std::countr_zero(k_class_sizes[2])),
    static_cast<std::uint32_t>(std::countr_zero(k_class_sizes[3])),
    static_cast<std::uint32_t>(std::countr_zero(k_class_sizes[4])),
};

// io_uring caps each registered iovec at 1 GiB and the table at 16384 entries.
inline constexpr std::uint32_t k_reg_chunk_shift = 30;
inline constexpr std::size_t k_reg_chunk = std::size_t{1} << k_reg_chunk_shift;
inline constexpr std::uint32_t k_max_registered_buffers = 1U << 14;

static_assert([] {
    for (std::size_t i = 0; i < k_num_classes; ++i) {
        const std::uint32_t sz = k_class_sizes[i];
        if (!std::has_single_bit(sz) || sz < 4096U || sz > k_reg_chunk) {
            return false;
        }
        if (i > 0 && sz <= k_class_sizes[i - 1]) {
            return false;
        }
    }
    return true;
}());

[[nodiscard]] constexpr std::size_t ClassIndex(SizeClass c) noexcept {
    return static_cast<std::size_t>(std::to_underlying(c));
}

[[nodiscard]] constexpr std::uint32_t ClassBytes(SizeClass c) noexcept {
    return k_class_sizes[ClassIndex(c)];
}

// Smallest SizeClass that fits `bytes`, or std::nullopt if 0 or > 1 MiB.
[[nodiscard]] constexpr std::optional<SizeClass> SizeClassFor(std::size_t bytes) noexcept {
    if (bytes == 0 || bytes > k_class_sizes.back()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < k_num_classes; ++i) {
        if (bytes <= k_class_sizes[i]) {
            return static_cast<SizeClass>(i);
        }
    }
    std::unreachable();
}

// Per-class slot counts; 0 reserves no memory and no io_uring table space.
struct BufferPoolConfig {
    std::array<std::uint32_t, k_num_classes> counts{};

    constexpr BufferPoolConfig& Set(SizeClass c, std::uint32_t slots) noexcept {
        counts[ClassIndex(c)] = slots;
        return *this;
    }
};

// Move-only RAII lease on one registered slot. Returning the slot in ~FixedBuffer
// is safe because a fiber never leaves an I/O call before its CQE arrives.
class FixedBuffer {
public:
    FixedBuffer() = default;

    FixedBuffer(FixedBuffer&& other) noexcept
        : rt_(std::exchange(other.rt_, nullptr)),
          data_(std::exchange(other.data_, nullptr)),
          slot_(other.slot_),
          buf_index_(other.buf_index_),
          cls_(other.cls_) {}

    FixedBuffer& operator=(FixedBuffer&& other) noexcept {
        if (this != &other) {
            Reset();
            rt_ = std::exchange(other.rt_, nullptr);
            data_ = std::exchange(other.data_, nullptr);
            slot_ = other.slot_;
            buf_index_ = other.buf_index_;
            cls_ = other.cls_;
        }
        return *this;
    }

    FixedBuffer(const FixedBuffer&) = delete;
    FixedBuffer& operator=(const FixedBuffer&) = delete;

    ~FixedBuffer() { Reset(); }

    [[nodiscard]] bool Empty() const noexcept { return rt_ == nullptr; }
    [[nodiscard]] std::byte* Data() noexcept { return data_; }
    [[nodiscard]] const std::byte* Data() const noexcept { return data_; }
    [[nodiscard]] std::uint32_t Size() const noexcept {
        assert(rt_ != nullptr);
        return ClassBytes(cls_);
    }
    [[nodiscard]] SizeClass Class() const noexcept {
        assert(rt_ != nullptr);
        return cls_;
    }
    [[nodiscard]] std::span<std::byte> Bytes() noexcept { return {data_, Size()}; }
    [[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return {data_, Size()}; }

private:
    friend class Runtime;

    FixedBuffer(Runtime* rt, std::byte* data, std::uint32_t slot, std::uint16_t buf_index,
                SizeClass cls) noexcept
        : rt_(rt), data_(data), slot_(slot), buf_index_(buf_index), cls_(cls) {}

    void Reset() noexcept;

    Runtime* rt_ = nullptr;
    std::byte* data_ = nullptr;
    std::uint32_t slot_ = 0;
    std::uint16_t buf_index_ = 0;
    SizeClass cls_ = SizeClass::K4;
};

// One 2 MiB-aligned mmap holding every configured class laid out largest first,
// so every slot is naturally aligned and never straddles a 1 GiB chunk boundary.
class BufferArena {
public:
    explicit BufferArena(const BufferPoolConfig& cfg);
    ~BufferArena();

    BufferArena(const BufferArena&) = delete;
    BufferArena& operator=(const BufferArena&) = delete;
    BufferArena(BufferArena&&) = delete;
    BufferArena& operator=(BufferArena&&) = delete;

    [[nodiscard]] std::byte* Base() const noexcept { return base_; }
    [[nodiscard]] std::size_t TotalBytes() const noexcept { return total_bytes_; }
    [[nodiscard]] std::size_t ClassOffset(SizeClass c) const noexcept {
        return class_offsets_[ClassIndex(c)];
    }

    // Cuts [0, total_bytes_) into <= 1 GiB iovecs for io_uring_register_buffers.
    [[nodiscard]] std::vector<iovec> Chunks() const;

private:
    std::array<std::size_t, k_num_classes> class_offsets_{};
    std::byte* base_ = nullptr;
    std::size_t total_bytes_ = 0;  // exact slot bytes (only these are pinned)
    std::size_t map_len_ = 0;      // rounded up to 2 MiB for MADV_HUGEPAGE
};

}  // namespace tinyio::next
