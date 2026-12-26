#include "tinyio-next/fixed_buffer.hpp"

#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <vector>

namespace tinyio::next {

namespace {

// 2 MiB alignment (base and length) lets MADV_HUGEPAGE back the arena with THP.
constexpr std::size_t k_thp_size = std::size_t{2} << 20;

constexpr std::size_t AlignUp(std::size_t v, std::size_t align) noexcept {
    return (v + align - 1) & ~(align - 1);
}

}  // namespace

BufferArena::BufferArena(const BufferPoolConfig& cfg) {
    static_assert(sizeof(std::size_t) >= 8);  // 5 * uint32_t * 1 MiB < 2^55, cannot overflow

    // Largest class first: each class size divides the previous one and 1 GiB,
    // so no padding is needed and no slot ever straddles two 1 GiB chunks.
    for (std::size_t i = k_num_classes; i-- > 0;) {
        class_offsets_[i] = total_bytes_;
        total_bytes_ += std::size_t{cfg.counts[i]} << k_class_shifts[i];
    }

    if (total_bytes_ == 0) {
        return;
    }

    const std::size_t chunks = (total_bytes_ + k_reg_chunk - 1) >> k_reg_chunk_shift;
    if (chunks > k_max_registered_buffers) {
        throw std::system_error(E2BIG, std::generic_category(),
                                "registered buffer table exceeds 16384 entries");
    }

    map_len_ = AlignUp(total_bytes_, k_thp_size);
    void* raw = ::mmap(nullptr, map_len_ + k_thp_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        throw std::system_error(errno, std::generic_category(), "mmap fixed buffers");
    }

    auto* const start = static_cast<std::byte*>(raw);
    auto* const end = start + map_len_ + k_thp_size;
    const auto misalign = reinterpret_cast<std::uintptr_t>(start) & (k_thp_size - 1);
    base_ = misalign == 0 ? start : start + (k_thp_size - misalign);
    if (base_ != start) {
        ::munmap(start, static_cast<std::size_t>(base_ - start));
    }
    if (base_ + map_len_ != end) {
        ::munmap(base_ + map_len_, static_cast<std::size_t>(end - (base_ + map_len_)));
    }
    (void)::madvise(base_, map_len_, MADV_HUGEPAGE);
}

BufferArena::~BufferArena() {
    if (base_ != nullptr) {
        ::munmap(base_, map_len_);
    }
}

std::vector<iovec> BufferArena::Chunks() const {
    std::vector<iovec> iovs;
    iovs.reserve((total_bytes_ + k_reg_chunk - 1) >> k_reg_chunk_shift);
    for (std::size_t off = 0; off < total_bytes_; off += k_reg_chunk) {
        iovs.push_back(
            {.iov_base = base_ + off, .iov_len = std::min(k_reg_chunk, total_bytes_ - off)});
    }
    return iovs;
}

}  // namespace tinyio::next
