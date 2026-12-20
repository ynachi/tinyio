#include <sys/socket.h>

#include <algorithm>
#include <cerrno>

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
    return Syscall<UniqueFd>("accept", [&](io_uring_sqe* sqe) {
        client_addr.addrlen = sizeof(sockaddr_storage);
        io_uring_prep_accept(sqe, server_fd.Get(), client_addr.GetMutable(), &client_addr.addrlen,
                             flags);
    });
}

Result<UniqueFd> IO::Accept(const UniqueFd& server_fd, const int flags) noexcept {
    return Syscall<UniqueFd>("accept", [&](io_uring_sqe* sqe) {
        io_uring_prep_accept(sqe, server_fd.Get(), nullptr, nullptr, flags);
    });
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
    return Syscall<void>("connect", [&](io_uring_sqe* sqe) {
        io_uring_prep_connect(sqe, fd.Get(), addr.Get(), addr.addrlen);
    });
}

Result<uint32_t> IO::Recv(const UniqueFd& fd, const std::span<std::byte> buf,
                          const int flags) noexcept {
    if (flags < 0) {
        return Error::FailErrno(EINVAL, "recv");
    }
    const auto len = static_cast<unsigned int>(std::min<size_t>(buf.size(), k_max_rw_len));
    return Syscall("recv", [&](io_uring_sqe* sqe) {
        io_uring_prep_recv(sqe, fd.Get(), buf.data(), len, flags);
    });
}

Result<void> IO::RecvExact(const UniqueFd& fd, std::span<std::byte> buf, const int flags) noexcept {
    CheckCanSubmit("recv_exact");
    if (flags < 0 || (flags & MSG_PEEK) != 0) {
        return Error::FailErrno(EINVAL, "recv_exact");
    }
    if (stopping_.load(std::memory_order_relaxed)) {
        return Error::FailErrno(ECANCELED, "recv_exact");
    }
    while (!buf.empty()) {
        TRY(const got, Recv(fd, buf, flags));
        if (got == 0) {
            return Error::FailErrno(EIO, "recv_exact");
        }
        buf = buf.subspan(got);
    }
    return {};
}

Result<uint32_t> IO::Send(const UniqueFd& fd, const std::span<const std::byte> buf,
                          const int flags) noexcept {
    if (flags < 0) {
        return Error::FailErrno(EINVAL, "send");
    }
    // Always MSG_NOSIGNAL: a caller passing other flags (MSG_MORE, ...) must
    // not get SIGPIPE back by accident.
    const int send_flags = flags | MSG_NOSIGNAL;
    const auto len = static_cast<unsigned int>(std::min<size_t>(buf.size(), k_max_rw_len));
    return Syscall("send", [&](io_uring_sqe* sqe) {
        io_uring_prep_send(sqe, fd.Get(), buf.data(), len, send_flags);
    });
}

Result<void> IO::SendAll(const UniqueFd& fd, std::span<const std::byte> buf,
                         const int flags) noexcept {
    CheckCanSubmit("send_all");
    if (flags < 0) {
        return Error::FailErrno(EINVAL, "send_all");
    }
    if (stopping_.load(std::memory_order_relaxed)) {
        return Error::FailErrno(ECANCELED, "send_all");
    }
    while (!buf.empty()) {
        TRY(const sent, Send(fd, buf, flags));
        if (sent == 0) {
            return Error::FailErrno(EIO, "send_all");
        }
        buf = buf.subspan(sent);
    }
    return {};
}

Result<uint32_t> IO::Poll(const UniqueFd& fd, const unsigned poll_mask) noexcept {
    return Syscall("poll",
                   [&](io_uring_sqe* sqe) { io_uring_prep_poll_add(sqe, fd.Get(), poll_mask); });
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
