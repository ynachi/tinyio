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

Result<unsigned int> FixedRegionRange(const ConstFixedRegion region, const char* op_name) noexcept {
    if (region.data == nullptr || region.size == 0) {
        return Error::FailErrno(EINVAL, op_name);
    }
    return static_cast<unsigned int>(std::min<size_t>(region.size, k_max_rw_len));
}

msghdr MakeMsgHdr(const std::span<const iovec> iovs) noexcept {
    msghdr msg{};
    msg.msg_iov = const_cast<iovec*>(iovs.data());
    msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovs.size());
    return msg;
}

}  // namespace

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
// ======================= Timed Methods =======================================
//

Result<UniqueFd> Timed::Accept(const UniqueFd& server_fd, SocketAddress& client_addr,
                               const int flags) const noexcept {
    return io_->Syscall<UniqueFd>(
        "accept",
        [&](io_uring_sqe* sqe) {
            client_addr.addrlen = sizeof(sockaddr_storage);
            io_uring_prep_accept(sqe, server_fd.Get(), client_addr.GetMutable(),
                                 &client_addr.addrlen, flags);
        },
        deadline_ns_);
}

Result<UniqueFd> Timed::Accept(const UniqueFd& server_fd, const int flags) const noexcept {
    return io_->Syscall<UniqueFd>(
        "accept",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_accept(sqe, server_fd.Get(), nullptr, nullptr, flags);
        },
        deadline_ns_);
}

Result<void> Timed::Connect(const UniqueFd& fd, const SocketAddress& addr) const noexcept {
    return io_->Syscall<void>(
        "connect",
        [&](io_uring_sqe* sqe) { io_uring_prep_connect(sqe, fd.Get(), addr.Get(), addr.addrlen); },
        deadline_ns_);
}

Result<uint32_t> Timed::Recv(const UniqueFd& fd, const std::span<const iovec> iovs,
                             const int flags) const noexcept {
    if (flags < 0 || iovs.size() > static_cast<size_t>(IOV_MAX)) {
        return Error::FailErrno(EINVAL, "recv");
    }
    if (iovs.size() <= 1) {
        void* const ptr = iovs.empty() ? nullptr : iovs[0].iov_base;
        const auto len =
            iovs.empty()
                ? 0U
                : static_cast<unsigned int>(std::min<size_t>(iovs[0].iov_len, k_max_rw_len));
        return io_->Syscall(
            "recv", [&](io_uring_sqe* sqe) { io_uring_prep_recv(sqe, fd.Get(), ptr, len, flags); },
            deadline_ns_);
    }

    msghdr msg = MakeMsgHdr(iovs);
    return io_->Syscall(
        "recv",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_recvmsg(sqe, fd.Get(), &msg, static_cast<unsigned int>(flags));
        },
        deadline_ns_);
}

Result<uint32_t> Timed::Send(const UniqueFd& fd, const std::span<const iovec> iovs,
                             const int flags) const noexcept {
    if (flags < 0 || iovs.size() > static_cast<size_t>(IOV_MAX)) {
        return Error::FailErrno(EINVAL, "send");
    }
    // Always MSG_NOSIGNAL: a caller passing other flags (MSG_MORE, ...) must
    // not get SIGPIPE back by accident.
    const int send_flags = flags | MSG_NOSIGNAL;
    if (iovs.size() <= 1) {
        const void* const ptr = iovs.empty() ? nullptr : iovs[0].iov_base;
        const auto len =
            iovs.empty()
                ? 0U
                : static_cast<unsigned int>(std::min<size_t>(iovs[0].iov_len, k_max_rw_len));
        return io_->Syscall(
            "send",
            [&](io_uring_sqe* sqe) { io_uring_prep_send(sqe, fd.Get(), ptr, len, send_flags); },
            deadline_ns_);
    }

    msghdr msg = MakeMsgHdr(iovs);
    return io_->Syscall(
        "send",
        [&](io_uring_sqe* sqe) {
            io_uring_prep_sendmsg(sqe, fd.Get(), &msg, static_cast<unsigned int>(send_flags));
        },
        deadline_ns_);
}

Result<uint32_t> Timed::Poll(const UniqueFd& fd, const unsigned poll_mask) const noexcept {
    return io_->Syscall(
        "poll", [&](io_uring_sqe* sqe) { io_uring_prep_poll_add(sqe, fd.Get(), poll_mask); },
        deadline_ns_);
}

//
// ======================= IO Methods ==========================================
//

Result<uint32_t> IO::Read(const UniqueFd& fd, FixedRegion region, const off_t file_offset,
                          const int rw_flags) noexcept {
    TRY_VOID(CheckOffset(file_offset, "read"));
    TRY(const safe_len, FixedRegionRange(region, "read"));
    return Syscall("read", [&](io_uring_sqe* sqe) {
        io_uring_prep_read_fixed(sqe, fd.Get(), region.data, safe_len,
                                 static_cast<std::uint64_t>(file_offset),
                                 static_cast<int>(region.buf_index));
        sqe->rw_flags = static_cast<__kernel_rwf_t>(rw_flags);
    });
}

Result<uint32_t> IO::Write(const UniqueFd& fd, const ConstFixedRegion region,
                           const off_t file_offset, const int rw_flags) noexcept {
    TRY_VOID(CheckOffset(file_offset, "write"));
    TRY(const safe_len, FixedRegionRange(region, "write"));
    return Syscall("write", [&](io_uring_sqe* sqe) {
        io_uring_prep_write_fixed(sqe, fd.Get(), region.data, safe_len,
                                  static_cast<std::uint64_t>(file_offset),
                                  static_cast<int>(region.buf_index));
        sqe->rw_flags = static_cast<__kernel_rwf_t>(rw_flags);
    });
}

Result<void> IO::Fsync(const UniqueFd& fd, const bool datasync) noexcept {
    return Syscall<void>("fsync", [&](io_uring_sqe* sqe) {
        io_uring_prep_fsync(sqe, fd.Get(), datasync ? IORING_FSYNC_DATASYNC : 0);
    });
}

Result<UniqueFd> IO::Open(const char* path, const int flags, const mode_t mode) noexcept {
    if (path == nullptr) {
        return Error::FailErrno(EINVAL, "open");
    }
    return Syscall<UniqueFd>(
        "open", [&](io_uring_sqe* sqe) { io_uring_prep_openat(sqe, AT_FDCWD, path, flags, mode); });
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

Result<UniqueFd> IO::Accept(const UniqueFd& server_fd, SocketAddress& client_addr,
                            const int flags) noexcept {
    return Timed(this, 0).Accept(server_fd, client_addr, flags);
}

Result<UniqueFd> IO::Accept(const UniqueFd& server_fd, const int flags) noexcept {
    return Timed(this, 0).Accept(server_fd, flags);
}

Result<struct statx> IO::Statx(const UniqueFd& fd, const unsigned int mask) noexcept {
    struct statx stx{};
    TRY_VOID(Syscall<void>("statx", [&](io_uring_sqe* sqe) {
        io_uring_prep_statx(sqe, fd.Get(), "", AT_EMPTY_PATH, mask, &stx);
    }));
    return stx;
}

Result<struct statx> IO::Statx(const char* path, const unsigned int mask,
                               const int flags) noexcept {
    if (path == nullptr) {
        return Error::FailErrno(EINVAL, "statx");
    }
    struct statx stx{};
    TRY_VOID(Syscall<void>("statx", [&](io_uring_sqe* sqe) {
        io_uring_prep_statx(sqe, AT_FDCWD, path, flags, mask, &stx);
    }));
    return stx;
}

Result<void> IO::Connect(const UniqueFd& fd, const SocketAddress& addr) noexcept {
    return Timed(this, 0).Connect(fd, addr);
}

Result<uint32_t> IO::Recv(const UniqueFd& fd, const std::span<const iovec> iovs,
                          const int flags) noexcept {
    return Timed(this, 0).Recv(fd, iovs, flags);
}

Result<uint32_t> IO::Send(const UniqueFd& fd, const std::span<const iovec> iovs,
                          const int flags) noexcept {
    return Timed(this, 0).Send(fd, iovs, flags);
}

Result<uint32_t> IO::Poll(const UniqueFd& fd, const unsigned poll_mask) noexcept {
    return Timed(this, 0).Poll(fd, poll_mask);
}

Result<void> IO::Remove(const char* path) noexcept {
    if (path == nullptr) {
        return Error::FailErrno(EINVAL, "remove");
    }
    return Syscall<void>(
        "remove", [&](io_uring_sqe* sqe) { io_uring_prep_unlinkat(sqe, AT_FDCWD, path, 0); });
}

Result<void> IO::Rename(const char* from, const char* to, const unsigned int flags) noexcept {
    if (from == nullptr || to == nullptr) {
        return Error::FailErrno(EINVAL, "rename");
    }
    return Syscall<void>("rename", [&](io_uring_sqe* sqe) {
        io_uring_prep_renameat(sqe, AT_FDCWD, from, AT_FDCWD, to, flags);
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
