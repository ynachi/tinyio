#include "tinyio/detail/stack.hpp"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>

#include "tinyio/check.hpp"
#include "tinyio/error.hpp"

#ifndef MADV_GUARD_INSTALL
#    define MADV_GUARD_INSTALL 102
#endif
#ifndef MADV_GUARD_REMOVE
#    define MADV_GUARD_REMOVE 103
#endif

#if __has_include(<valgrind/valgrind.h>)
#    include <valgrind/valgrind.h>
#    define TINYIO_HAVE_VALGRIND 1
#else
#    define TINYIO_HAVE_VALGRIND 0
#    define VALGRIND_STACK_REGISTER(start, end) (0U)
#    define VALGRIND_STACK_DEREGISTER(id) ((void)0)
#endif

namespace tinyio::detail::stack {

namespace {

constexpr std::size_t k_target_slab_bytes = 32ULL * 1024 * 1024;
constexpr std::size_t k_max_slab_bytes = 256ULL * 1024 * 1024;
constexpr std::size_t k_min_slots_per_slab = 256;
constexpr std::size_t k_guard_batch = 128;

// process_madvise() target meaning "the calling process". This is the value
// the kernel has accepted since 6.17. It is deliberately NOT taken from
// PIDFD_SELF_PROCESS in the system headers: 6.15 and 6.16 defined it as
// -20000, and current kernels treat -20000 as an ordinary fd and fail with
// EBADF. What matters is the running kernel, not the installed headers.
constexpr int k_pidfd_self_process = -10001;

// Keeps every size sum and page round-up in a StackArena far from overflow.
constexpr std::size_t k_max_stack_part = static_cast<std::size_t>(PTRDIFF_MAX) / 4U;

[[nodiscard]] std::size_t AlignUp(const std::size_t value, const std::size_t alignment) noexcept {
    return (value + alignment - 1U) & ~(alignment - 1U);
}

[[nodiscard]] std::size_t QueryPageSize() noexcept {
    const long page_long = ::sysconf(_SC_PAGESIZE);
    return page_long > 0 ? static_cast<std::size_t>(page_long) : 4096U;
}

[[nodiscard]] int InstallGuardPages(const std::span<const iovec> iovecs,
                                    const std::size_t guard_size) noexcept {
    std::size_t idx = 0;
    while (idx < iovecs.size()) {
        const std::size_t batch =
            std::min<std::size_t>(iovecs.size() - idx, static_cast<std::size_t>(IOV_MAX));
        const long rc = ::syscall(SYS_process_madvise, k_pidfd_self_process, iovecs.data() + idx,
                                  batch, MADV_GUARD_INSTALL, 0U);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        const auto advised_slots = static_cast<std::size_t>(rc) / guard_size;
        if (advised_slots == 0) {
            return EIO;
        }
        idx += advised_slots;
    }
    return 0;
}

// The errors an unsupported kernel or a seccomp filter produce. They show up
// as a failed spawn, so say once what they mean.
void ExplainGuardFailure(const int err) noexcept {
    if (err != EBADF && err != EINVAL && err != ENOSYS && err != EPERM) {
        return;
    }
    static std::atomic<bool> explained{false};
    if (explained.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    TINYIO_LOG(error,
               "process_madvise(MADV_GUARD_INSTALL) failed: {}. Guarded fiber stacks need "
               "Linux 6.18+ and a seccomp policy that allows process_madvise; "
               "IoOptions::guard_size = 0 runs without guard pages.",
               std::strerror(err));
}

}  // namespace

bool StackArena::SizesValid(const std::size_t usable_size, const std::size_t guard_size,
                            const std::size_t header_size) noexcept {
    return usable_size <= k_max_stack_part && guard_size <= k_max_stack_part &&
           header_size <= k_max_stack_part;
}

struct StackArena::Slab {
    std::byte* base = nullptr;
    std::size_t mapped_bytes = 0;
    std::uint32_t capacity = 0;
    std::uint32_t armed_end = 0;
    std::uint32_t in_use = 0;
    std::vector<std::uint32_t> free_slots;
    Slab* avail_prev = nullptr;
    Slab* avail_next = nullptr;
    bool on_avail = false;

    Slab() noexcept = default;
    Slab(const Slab&) = delete;
    Slab& operator=(const Slab&) = delete;
    Slab(Slab&&) = delete;
    Slab& operator=(Slab&&) = delete;

    ~Slab() noexcept {
        if (base != nullptr) {
            (void)::munmap(base, mapped_bytes);
            base = nullptr;
        }
    }

    [[nodiscard]] bool HasFreeOrUnarmed() const noexcept {
        return !free_slots.empty() || armed_end < capacity;
    }
};

StackArena::StackArena(const std::size_t usable_size, const std::size_t guard_size,
                       const std::size_t header_size) noexcept
    : page_size_(QueryPageSize()),
      header_size_(AlignUp(header_size, 64U)),
      guard_size_(AlignUp(guard_size, page_size_)),
      usable_alloc_(NormalizeUsableAlloc(usable_size)),
      usable_size_(usable_alloc_ - header_size_),
      slot_stride_(guard_size_ + usable_alloc_) {
    // Callers validate user-supplied sizes with SizesValid() first, so this
    // only fires on a programming error.
    TINYIO_CHECK(SizesValid(usable_size, guard_size, header_size))
        << "StackArena: stack, guard or header size too large";
    TINYIO_CHECK(usable_size_ >= usable_size) << "StackArena: usable size below the request";
    const std::size_t desired_slots =
        std::max<std::size_t>(k_min_slots_per_slab, k_target_slab_bytes / slot_stride_);
    const std::size_t max_slots = std::max<std::size_t>(1U, k_max_slab_bytes / slot_stride_);
    slots_per_slab_ = std::min<std::size_t>(
        {desired_slots, max_slots, static_cast<std::size_t>(std::numeric_limits<uint32_t>::max())});
}

StackArena::~StackArena() noexcept {
    avail_head_ = nullptr;
    avail_tail_ = nullptr;
    slabs_.clear();
}

std::size_t StackArena::NormalizeUsableAlloc(const std::size_t usable_size) const noexcept {
    // The header sits on top of the usable stack, not inside it, so a fiber
    // always gets at least the stack it asked for.
    const std::size_t usable = std::max<std::size_t>(usable_size, page_size_ * 4U);
    return AlignUp(usable + header_size_, page_size_);
}

void StackArena::LinkAvailable(Slab* slab) noexcept {
    if (slab->on_avail) {
        return;
    }
    slab->avail_prev = avail_tail_;
    slab->avail_next = nullptr;
    if (avail_tail_ != nullptr) {
        avail_tail_->avail_next = slab;
    } else {
        avail_head_ = slab;
    }
    avail_tail_ = slab;
    slab->on_avail = true;
}

void StackArena::UnlinkAvailable(Slab* slab) noexcept {
    if (!slab->on_avail) {
        return;
    }
    if (slab->avail_prev != nullptr) {
        slab->avail_prev->avail_next = slab->avail_next;
    } else {
        avail_head_ = slab->avail_next;
    }
    if (slab->avail_next != nullptr) {
        slab->avail_next->avail_prev = slab->avail_prev;
    } else {
        avail_tail_ = slab->avail_prev;
    }
    slab->avail_prev = nullptr;
    slab->avail_next = nullptr;
    slab->on_avail = false;
}

void StackArena::DestroySlab(Slab* slab) noexcept {
    UnlinkAvailable(slab);
    for (std::size_t i = 0; i < slabs_.size(); ++i) {
        if (slabs_[i].get() == slab) {
            if (i + 1U < slabs_.size()) {
                slabs_[i] = std::move(slabs_.back());
            }
            slabs_.pop_back();
            return;
        }
    }
}

Result<StackArena::Slab*> StackArena::AddSlab() noexcept {
    const std::size_t mapped_bytes = slots_per_slab_ * slot_stride_;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_STACK
    flags |= MAP_STACK;
#endif

    void* mapping = ::mmap(nullptr, mapped_bytes, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (mapping == MAP_FAILED) {
        return Error::FailErrno(errno, "mmap_stack_slab");
    }

    // Prevent khugepaged from collapsing sparse 4 KiB stack faults into 2 MiB pages.
    (void)::madvise(mapping, mapped_bytes, MADV_NOHUGEPAGE);

    std::unique_ptr<Slab> slab(new (std::nothrow) Slab());
    if (!slab) {
        (void)::munmap(mapping, mapped_bytes);
        return Error::FailErrno(ENOMEM, "alloc_stack_slab");
    }
    slab->base = static_cast<std::byte*>(mapping);
    slab->mapped_bytes = mapped_bytes;
    slab->capacity = static_cast<std::uint32_t>(slots_per_slab_);

    try {
        slab->free_slots.reserve(std::min<std::size_t>(k_guard_batch, slots_per_slab_));
        slabs_.push_back(std::move(slab));
    } catch (...) {
        return Error::FailErrno(ENOMEM, "alloc_stack_slab");
    }

    Slab* raw = slabs_.back().get();
    ++empty_slabs_;
    LinkAvailable(raw);
    return raw;
}

Result<void> StackArena::ArmNextChunk(Slab& slab) noexcept {
    const std::uint32_t remaining = slab.capacity - slab.armed_end;
    const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(remaining, k_guard_batch));
    const std::uint32_t chunk_end = slab.armed_end + count;

    if (guard_size_ > 0) {
        std::array<iovec, k_guard_batch> iovecs{};
        for (std::uint32_t i = 0; i < count; ++i) {
            iovecs[i].iov_base =
                slab.base + static_cast<std::size_t>(slab.armed_end + i) * slot_stride_;
            iovecs[i].iov_len = guard_size_;
        }
        if (const int err = InstallGuardPages(std::span{iovecs.data(), count}, guard_size_);
            err != 0) {
            ExplainGuardFailure(err);
            return Error::FailErrno(err, "madvise_guard");
        }
    }

    try {
        slab.free_slots.reserve(slab.free_slots.size() + count);
    } catch (...) {
        return Error::FailErrno(ENOMEM, "arm_stack_chunk");
    }

    // Push in reverse order so the lowest indices pop first.
    for (std::uint32_t i = chunk_end; i > slab.armed_end; --i) {
        slab.free_slots.push_back(i - 1U);
    }
    slab.armed_end = chunk_end;
    return {};
}

Result<Stack> StackArena::Allocate() noexcept {
    Slab* slab = avail_head_;
    if (slab == nullptr) {
        TRY(new_slab, AddSlab());
        slab = new_slab;
    }

    if (slab->free_slots.empty()) {
        TRY_VOID(ArmNextChunk(*slab));
    }

    const std::uint32_t slot_idx = slab->free_slots.back();
    slab->free_slots.pop_back();
    if (slab->in_use == 0) {
        TINYIO_CHECK(empty_slabs_ > 0) << "StackArena empty_slabs_ underflow";
        --empty_slabs_;
    }
    ++slab->in_use;
    ++active_slots_;

    if (!slab->HasFreeOrUnarmed()) {
        UnlinkAvailable(slab);
    }

    auto* slot_base = slab->base + static_cast<std::size_t>(slot_idx) * slot_stride_;
    auto* low = slot_base + guard_size_;
    auto* high = slot_base + slot_stride_ - header_size_;

    Stack stack;
    stack.mapping = slot_base;
    stack.mapping_size = slot_stride_;
    stack.low = low;
    stack.high = high;
    stack.usable_size = usable_size_;
    stack.valgrind_id = VALGRIND_STACK_REGISTER(stack.low, stack.high);
    stack.owner_slab = slab;
    return stack;
}

void StackArena::Deallocate(Stack& stack) noexcept {
    if (stack.owner_slab == nullptr) {
        ReleaseStack(stack);
        return;
    }

    if (stack.valgrind_id != 0U) {
        VALGRIND_STACK_DEREGISTER(stack.valgrind_id);
        stack.valgrind_id = 0;
    }

    auto* slab = static_cast<Slab*>(stack.owner_slab);
    auto* slot_base = static_cast<std::byte*>(stack.mapping);
    const auto offset = static_cast<std::size_t>(slot_base - slab->base);
    TINYIO_CHECK(slot_base >= slab->base && offset < slab->mapped_bytes &&
                 (offset % slot_stride_) == 0)
        << "StackArena::Deallocate on a pointer outside its owning slab";

    const auto slot_idx = static_cast<std::uint32_t>(offset / slot_stride_);
    const bool was_full = !slab->HasFreeOrUnarmed();

    TINYIO_CHECK(slab->in_use > 0 && active_slots_ > 0) << "StackArena slot refcount underflow";
    --slab->in_use;
    --active_slots_;

    if (slab->in_use == 0 && empty_slabs_ >= 1U) {
        DestroySlab(slab);
        stack = Stack{};
        return;
    }

    if (slab->in_use == 0) {
        ++empty_slabs_;
    }

    // Advise the usable + header bytes (above the guard page) as MADV_FREE so
    // cold physical pages can be reclaimed under pressure while MADV_GUARD_INSTALL
    // markers below stack.low stay intact.
    const std::size_t release_len =
        static_cast<std::size_t>((slot_base + slot_stride_) - stack.low);
    (void)::madvise(stack.low, release_len, MADV_FREE);

    try {
        slab->free_slots.push_back(slot_idx);
    } catch (...) {
        // Reserve in ArmNextChunk() pre-sizes free_slots to >= count; fallback
        // leaks nothing worse than an unreachable slot if std::bad_alloc occurs.
    }
    if (was_full) {
        LinkAvailable(slab);
    }

    stack = Stack{};
}

Result<Stack> AllocateStack(std::size_t usable_size, std::size_t guard_size) noexcept {
    const std::size_t page = QueryPageSize();
    usable_size = std::max<std::size_t>(usable_size, page * 4U);
    usable_size = AlignUp(usable_size, page);
    guard_size = AlignUp(guard_size, page);

    if (usable_size > static_cast<std::size_t>(PTRDIFF_MAX) ||
        guard_size > static_cast<std::size_t>(PTRDIFF_MAX) - usable_size) {
        return Error::FailErrno(ENOMEM, "allocate_stack");
    }

    const std::size_t mapping_size = guard_size + usable_size;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_STACK
    flags |= MAP_STACK;
#endif

    void* mapping = ::mmap(nullptr, mapping_size, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (mapping == MAP_FAILED) {
        return Error::FailErrno(errno, "mmap_stack");
    }

    (void)::madvise(mapping, mapping_size, MADV_NOHUGEPAGE);

    auto* base = static_cast<std::byte*>(mapping);
    auto* low = base + guard_size;
    if (guard_size > 0) {
        if (::madvise(base, guard_size, MADV_GUARD_INSTALL) != 0) {
            const int err = errno;
            (void)::munmap(mapping, mapping_size);
            return Error::FailErrno(err, "madvise_guard");
        }
    }

    Stack stack;
    stack.mapping = mapping;
    stack.mapping_size = mapping_size;
    stack.low = low;
    stack.high = low + usable_size;
    stack.usable_size = usable_size;
    stack.valgrind_id = VALGRIND_STACK_REGISTER(stack.low, stack.high);
    return stack;
}

void ReleaseStack(Stack& stack) noexcept {
    if (stack.mapping == nullptr) {
        return;
    }
    if (stack.valgrind_id != 0U) {
        VALGRIND_STACK_DEREGISTER(stack.valgrind_id);
        stack.valgrind_id = 0;
    }
    (void)::munmap(stack.mapping, stack.mapping_size);
    stack = Stack{};
}

}  // namespace tinyio::detail::stack
