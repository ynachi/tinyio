#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <climits>

#include "tinyio/net/net.hpp"
#include "tinyio/runtime/runtime.hpp"

namespace tinyio {
namespace {

// An offset is a file position, or -1 for "the file's current position".
// Anything below -1 would wrap to a huge u64 in the SQE.
Result<void> CheckOffset(const off_t offset, const char* op_name) noexcept {
    if (offset < -1) {
        return Error::FailErrno(EINVAL, op_name);
    }
    return {};
}

}  // namespace

const FixedBufferPool* IO::BufferPool(const size_t slot_size) const noexcept {
    return FindPool(slot_size);
}

FixedBufferPool* IO::FindPool(const size_t slot_size) const noexcept {
    for (const auto& pool : buffer_pools_) {
        if (pool->SlotSize() == slot_size) {
            return pool.get();
        }
    }
    return nullptr;
}

Result<FixedBufferPool*> IO::RequirePool(const size_t slot_size, const char* op_name) noexcept {
    TINYIO_CHECK(!buffer_pools_.empty())
        << op_name << ": no buffer pool configured (IoOptions::buffer_pools)";
    // No fallback: a slot comes from the class of that exact size, or not at
    // all. A full class never borrows from another one.
    FixedBufferPool* pool = FindPool(slot_size);
    if (pool == nullptr) {
        return Error::FailErrno(ENOENT, op_name);
    }
    return pool;
}

bool IO::OwnsPool(const FixedBufferPool* pool) const noexcept {
    return pool != nullptr && pool->Owner() == this && pool->Registered();
}

Result<FixedBuffer> IO::TakeFixedBuffer(const size_t slot_size) noexcept {
    TRY(pool, RequirePool(slot_size, "take_fixed_buffer"));
    return pool->Take();
}

Result<FixedBuffer> IO::AcquireFixedBuffer(const size_t slot_size) noexcept {
    TRY(pool, RequirePool(slot_size, "acquire_fixed_buffer"));
    return pool->Acquire(*this);
}

Result<unsigned int> IO::FixedRegionRange(const ConstFixedRegion region,
                                          const char* op_name) const noexcept {
    // The region names a pool, and only a pool of this runtime is registered
    // with this ring.
    TINYIO_CHECK(OwnsPool(region.Pool()))
        << op_name << ": the buffer is not registered with this runtime";
    if (region.Size() == 0) {
        return Error::FailErrno(EINVAL, op_name);
    }
    return static_cast<unsigned int>(std::min(region.Size(), k_max_rw_len));
}

Result<void> IO::Close(const int fd) noexcept {
    return Syscall<void>("close", [&](io_uring_sqe* sqe) { io_uring_prep_close(sqe, fd); });
}

Result<void> IO::Close(UniqueFd fd) noexcept {
    if (!fd.Valid()) {
        return {};
    }

    return Syscall<void>("close",
                         [&](io_uring_sqe* sqe) { io_uring_prep_close(sqe, fd.Release()); });
}

//
// ======================= IO Methods ==========================================
//

Result<uint32_t> IO::ReadUntil(const UniqueFd& fd, const std::span<std::byte> buf,
                               const off_t offset, const uint64_t deadline_ns) noexcept {
    TRY_VOID(CheckOffset(offset, "read"));
    // A span past the kernel's per-op cap would truncate through the unsigned
    // SQE length; clamp so the caller gets a short read instead of a wrong one.
    const auto len = static_cast<unsigned int>(std::min(buf.size(), k_max_rw_len));
    return Syscall(
        "read",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_read(sqe, fd.Get(), buf.data(), len, static_cast<std::uint64_t>(offset));
        },
        deadline_ns);
}

Result<void> IO::ReadExactUntil(const UniqueFd& fd, std::span<std::byte> buf, off_t offset,
                                const uint64_t deadline_ns) noexcept {
    TRY_VOID(CheckOffset(offset, "read_exact"));
    if (deadline_ns != 0 && NowNs() >= deadline_ns) {
        return Error::FailErrno(ETIMEDOUT, "read_exact");
    }
    while (!buf.empty()) {
        TRY(const n, ReadUntil(fd, buf, offset, deadline_ns));
        if (n == 0) {
            return Error::FailErrno(EIO, "read_exact");
        }
        buf = buf.subspan(n);
        if (offset >= 0) {
            offset += static_cast<off_t>(n);
        }
    }
    return {};
}

Result<uint32_t> IO::WriteUntil(const UniqueFd& fd, const std::span<const std::byte> buf,
                                const off_t offset, const uint64_t deadline_ns) noexcept {
    TRY_VOID(CheckOffset(offset, "write"));
    // Same clamp as Read: a partial write beats a truncated length.
    const auto len = static_cast<unsigned int>(std::min(buf.size(), k_max_rw_len));
    return Syscall(
        "write",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_write(sqe, fd.Get(), buf.data(), len, static_cast<std::uint64_t>(offset));
        },
        deadline_ns);
}

Result<void> IO::WriteAllUntil(const UniqueFd& fd, std::span<const std::byte> buf, off_t offset,
                               const uint64_t deadline_ns) noexcept {
    TRY_VOID(CheckOffset(offset, "write_all"));
    if (deadline_ns != 0 && NowNs() >= deadline_ns) {
        return Error::FailErrno(ETIMEDOUT, "write_all");
    }
    while (!buf.empty()) {
        TRY(const n, WriteUntil(fd, buf, offset, deadline_ns));
        if (n == 0) {
            return Error::FailErrno(EIO, "write_all");
        }
        buf = buf.subspan(n);
        if (offset >= 0) {
            offset += static_cast<off_t>(n);
        }
    }
    return {};
}

Result<uint32_t> IO::ReadFixed(const UniqueFd& fd, FixedRegion region,
                               const off_t file_offset) noexcept {
    TRY_VOID(CheckOffset(file_offset, "read_fixed"));
    TRY(const safe_len, FixedRegionRange(region, "read_fixed"));
    return Syscall("read_fixed", [&](io_uring_sqe* sqe) {
        io_uring_prep_read_fixed(sqe, fd.Get(), region.Ptr(), safe_len,
                                 static_cast<std::uint64_t>(file_offset),
                                 static_cast<int>(region.Index()));
    });
}

Result<uint32_t> IO::ReadFixed(const UniqueFd& fd, FixedBuffer& buf,
                               const off_t file_offset) noexcept {
    return ReadFixed(fd, static_cast<FixedRegion>(buf), file_offset);
}

Result<uint32_t> IO::WriteFixed(const UniqueFd& fd, const ConstFixedRegion region,
                                const off_t file_offset, const int rw_flags) noexcept {
    TRY_VOID(CheckOffset(file_offset, "write_fixed"));
    TRY(const safe_len, FixedRegionRange(region, "write_fixed"));
    return Syscall("write_fixed", [&](io_uring_sqe* sqe) {
        io_uring_prep_write_fixed(sqe, fd.Get(), region.Ptr(), safe_len,
                                  static_cast<std::uint64_t>(file_offset),
                                  static_cast<int>(region.Index()));
        sqe->rw_flags = static_cast<__kernel_rwf_t>(rw_flags);
    });
}

Result<uint32_t> IO::WriteFixed(const UniqueFd& fd, const FixedBuffer& buf, const off_t file_offset,
                                const int rw_flags) noexcept {
    return WriteFixed(fd, static_cast<ConstFixedRegion>(buf), file_offset, rw_flags);
}

Result<uint32_t> IO::ReadvUntil(const UniqueFd& fd, std::span<const iovec> iovecs,
                                const off_t offset, const uint64_t deadline_ns) noexcept {
    TRY_VOID(CheckOffset(offset, "readv"));
    if (iovecs.size() > static_cast<size_t>(IOV_MAX)) {
        return Error::FailErrno(EINVAL, "readv");
    }
    return Syscall(
        "readv",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_readv(sqe, fd.Get(), iovecs.data(),
                                static_cast<unsigned int>(iovecs.size()),
                                static_cast<std::uint64_t>(offset));
        },
        deadline_ns);
}

Result<uint32_t> IO::WritevUntil(const UniqueFd& fd, std::span<const iovec> iovecs,
                                 const off_t offset, const int rw_flags,
                                 const uint64_t deadline_ns) noexcept {
    TRY_VOID(CheckOffset(offset, "writev"));
    if (iovecs.size() > static_cast<size_t>(IOV_MAX)) {
        return Error::FailErrno(EINVAL, "writev");
    }
    return Syscall(
        "writev",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_writev2(sqe, fd.Get(), iovecs.data(),
                                  static_cast<unsigned int>(iovecs.size()),
                                  static_cast<std::uint64_t>(offset), rw_flags);
        },
        deadline_ns);
}

Result<void> IO::Fsync(const UniqueFd& fd, const bool datasync) noexcept {
    return Syscall<void>("fsync", [&](io_uring_sqe* sqe) {
        io_uring_prep_fsync(sqe, fd.Get(), datasync ? IORING_FSYNC_DATASYNC : 0);
    });
}

Result<UniqueFd> IO::Open(const std::filesystem::path& path, const int flags,
                          const mode_t mode) noexcept {
    return Syscall<UniqueFd>("open", [&](io_uring_sqe* sqe) {
        io_uring_prep_openat(sqe, AT_FDCWD, path.c_str(), flags, mode);
    });
}

Result<void> IO::Fallocate(const UniqueFd& fd, const int mode, const off_t offset,
                           const off_t len) noexcept {
    if (offset < 0 || len <= 0) {
        return Error::FailErrno(EINVAL, "fallocate");
    }
    return Syscall<void>("fallocate", [&](io_uring_sqe* sqe) {
        io_uring_prep_fallocate(sqe, fd.Get(), mode, static_cast<std::uint64_t>(offset),
                                static_cast<std::uint64_t>(len));
    });
}

Result<void> IO::Ftruncate(const UniqueFd& fd, const off_t len) noexcept {
    if (len < 0) {
        return Error::FailErrno(EINVAL, "ftruncate");
    }
    return Syscall<void>("ftruncate",
                         [&](io_uring_sqe* sqe) { io_uring_prep_ftruncate(sqe, fd.Get(), len); });
}

Result<UniqueFd> IO::AcceptUntil(const UniqueFd& server_fd, SocketAddress& client_addr,
                                 const int flags, const uint64_t deadline_ns) noexcept {
    return Syscall<UniqueFd>(
        "accept",
        [&](io_uring_sqe* sqe) {
            client_addr.addrlen = sizeof(sockaddr_storage);
            io_uring_prep_accept(sqe, server_fd.Get(), client_addr.GetMutable(),
                                 &client_addr.addrlen, flags);
        },
        deadline_ns);
}

Result<UniqueFd> IO::AcceptUntil(const UniqueFd& server_fd, const int flags,
                                 const uint64_t deadline_ns) noexcept {
    return Syscall<UniqueFd>(
        "accept",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_accept(sqe, server_fd.Get(), nullptr, nullptr, flags);
        },
        deadline_ns);
}

Result<struct statx> IO::Statx(const UniqueFd& fd, const unsigned int mask) noexcept {
    struct statx stx{};
    TRY_VOID(Syscall<void>("statx", [&](io_uring_sqe* sqe) {
        io_uring_prep_statx(sqe, fd.Get(), "", AT_EMPTY_PATH, mask, &stx);
    }));
    return stx;
}

Result<struct statx> IO::Statx(const std::filesystem::path& path, const unsigned int mask,
                               const int flags) noexcept {
    struct statx stx{};
    TRY_VOID(Syscall<void>("statx", [&](io_uring_sqe* sqe) {
        io_uring_prep_statx(sqe, AT_FDCWD, path.c_str(), flags, mask, &stx);
    }));
    return stx;
}

Result<void> IO::ConnectUntil(const UniqueFd& fd, const SocketAddress& addr,
                              const uint64_t deadline_ns) noexcept {
    return Syscall<void>(
        "connect",
        [&](io_uring_sqe* sqe) { io_uring_prep_connect(sqe, fd.Get(), addr.Get(), addr.addrlen); },
        deadline_ns);
}

Result<uint32_t> IO::RecvUntil(const UniqueFd& fd, const std::span<std::byte> buf, const int flags,
                               const uint64_t deadline_ns) noexcept {
    const auto len = static_cast<unsigned int>(std::min(buf.size(), k_max_rw_len));
    return Syscall(
        "recv",
        [&](io_uring_sqe* sqe) { io_uring_prep_recv(sqe, fd.Get(), buf.data(), len, flags); },
        deadline_ns);
}

Result<void> IO::RecvExactUntil(const UniqueFd& fd, std::span<std::byte> buf, const int flags,
                                const uint64_t deadline_ns) noexcept {
    // MSG_PEEK never consumes, so the loop would copy the same bytes again.
    if ((flags & MSG_PEEK) != 0) {
        return Error::FailErrno(EINVAL, "recv_exact");
    }
    if (deadline_ns != 0 && NowNs() >= deadline_ns) {
        return Error::FailErrno(ETIMEDOUT, "recv_exact");
    }
    while (!buf.empty()) {
        TRY(const n, RecvUntil(fd, buf, flags, deadline_ns));
        if (n == 0) {
            return Error::FailErrno(EIO, "recv_exact");
        }
        buf = buf.subspan(n);
    }
    return {};
}

Result<uint32_t> IO::SendUntil(const UniqueFd& fd, const std::span<const std::byte> buf,
                               const int flags, const uint64_t deadline_ns) noexcept {
    const auto len = static_cast<unsigned int>(std::min(buf.size(), k_max_rw_len));
    // Always MSG_NOSIGNAL: a caller passing other flags (MSG_MORE, ...) must
    // not get SIGPIPE back by accident.
    const int send_flags = flags | MSG_NOSIGNAL;
    return Syscall(
        "send",
        [&](io_uring_sqe* sqe) { io_uring_prep_send(sqe, fd.Get(), buf.data(), len, send_flags); },
        deadline_ns);
}

Result<void> IO::SendAllUntil(const UniqueFd& fd, std::span<const std::byte> buf, const int flags,
                              const uint64_t deadline_ns) noexcept {
    if (deadline_ns != 0 && NowNs() >= deadline_ns) {
        return Error::FailErrno(ETIMEDOUT, "send_all");
    }
    while (!buf.empty()) {
        TRY(const n, SendUntil(fd, buf, flags, deadline_ns));
        if (n == 0) {
            return Error::FailErrno(EIO, "send_all");
        }
        buf = buf.subspan(n);
    }
    return {};
}

Result<uint32_t> IO::PollUntil(const UniqueFd& fd, const unsigned poll_mask,
                               const uint64_t deadline_ns) noexcept {
    return Syscall(
        "poll", [&](io_uring_sqe* sqe) { io_uring_prep_poll_add(sqe, fd.Get(), poll_mask); },
        deadline_ns);
}

Result<void> IO::Remove(const std::filesystem::path& path) noexcept {
    return Syscall<void>("remove", [&](io_uring_sqe* sqe) {
        io_uring_prep_unlinkat(sqe, AT_FDCWD, path.c_str(), 0);
    });
}

Result<void> IO::Rename(const std::filesystem::path& from,
                        const std::filesystem::path& to) noexcept {
    return Syscall<void>("rename", [&](io_uring_sqe* sqe) {
        io_uring_prep_renameat(sqe, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 0);
    });
}

Result<void> IO::SleepForNs(const std::chrono::nanoseconds duration) noexcept {
    if (duration.count() <= 0) {
        return {};
    }

    __kernel_timespec ts;
    const auto ns = duration.count();
    ts.tv_sec = ns / 1'000'000'000LL;
    ts.tv_nsec = ns % 1'000'000'000LL;

    // A timeout SQE completes with -ETIME when it fires: that is success here.
    auto r = Syscall<void>("sleep_for",
                           [&](io_uring_sqe* sqe) { io_uring_prep_timeout(sqe, &ts, 0U, 0U); });
    if (!r && r.error().Value() == ETIME) {
        return {};
    }
    return r;
}

}  // namespace tinyio
