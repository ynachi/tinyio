#include <arpa/inet.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/detail/sanitizer_hooks.hpp"
#include "tinyio/net/net.hpp"
#include "tinyio/net/tcp_listener.hpp"
#include "tinyio/runtime/runtime.hpp"

static_assert(sizeof(tinyio::UniqueFd) == sizeof(int));
static_assert(sizeof(tinyio::Error) == 16);

using namespace tinyio;
using namespace std::chrono_literals;

namespace {

iovec MakeIov(void* ptr, const size_t len) noexcept { return {.iov_base = ptr, .iov_len = len}; }

iovec MakeIov(const void* ptr, const size_t len) noexcept {
    return {.iov_base = const_cast<void*>(ptr), .iov_len = len};
}

template <typename Handle>
Result<void> SendAll(Handle&& h, const UniqueFd& fd, const void* data, size_t len,
                     const int flags = 0) noexcept {
    const auto* ptr = static_cast<const std::byte*>(data);
    while (len > 0) {
        const iovec iov = MakeIov(ptr, len);
        TRY(sent, h.Send(fd, std::span{&iov, 1}, flags));
        if (sent == 0) {
            return Error::FailErrno(EIO, "send_all");
        }
        ptr += sent;
        len -= sent;
    }
    return {};
}

template <typename Handle>
Result<void> RecvExact(Handle&& h, const UniqueFd& fd, void* data, size_t len,
                       const int flags = 0) noexcept {
    auto* ptr = static_cast<std::byte*>(data);
    while (len > 0) {
        const iovec iov = MakeIov(ptr, len);
        TRY(got, h.Recv(fd, std::span{&iov, 1}, flags));
        if (got == 0) {
            return Error::FailErrno(EIO, "recv_exact");
        }
        ptr += got;
        len -= got;
    }
    return {};
}

}  // namespace

TEST(IOCorrectnessTest, FileWriteReadRoundtrip) {
    FixedBufferPool pool(4096, 1);
    IO io{0, IoOptions{}};
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    ASSERT_TRUE(io.RegisterBuffers(iovs).has_value());

    (void)io.Spawn([&pool](IO& fio) noexcept {
        auto file_path = std::filesystem::temp_directory_path() / "tinyio_test_file.txt";

        auto fd_res = fio.Open(file_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        auto buf_res = pool.Take();
        ASSERT_TRUE(buf_res.has_value());
        auto& fixed_buf = *buf_res;

        std::string_view test_data = "Hello, tinyio!";
        std::memcpy(fixed_buf.Span().data(), test_data.data(), test_data.size());

        auto write_res = fio.Write(fd, fixed_buf.Slice(0, test_data.size()), 0);
        ASSERT_TRUE(write_res.has_value());
        EXPECT_EQ(*write_res, test_data.size());

        auto fsync_res = fio.Fsync(fd);
        EXPECT_TRUE(fsync_res.has_value());

        std::memset(fixed_buf.Span().data(), 0, test_data.size());
        auto read_res = fio.Read(fd, fixed_buf.Slice(0, test_data.size()), 0);
        ASSERT_TRUE(read_res.has_value());
        EXPECT_EQ(*read_res, test_data.size());
        EXPECT_EQ(
            std::string_view(reinterpret_cast<const char*>(fixed_buf.Span().data()), *read_res),
            test_data);

        // Implicit conversion reads/writes the full buffer.
        std::memset(fixed_buf.Span().data(), 'W', fixed_buf.Span().size());
        auto full_w = fio.Write(fd, fixed_buf, 0);
        ASSERT_TRUE(full_w.has_value());
        EXPECT_EQ(*full_w, fixed_buf.Span().size());

        std::memset(fixed_buf.Span().data(), 0, fixed_buf.Span().size());
        auto full_r = fio.Read(fd, fixed_buf, 0);
        ASSERT_TRUE(full_r.has_value());
        EXPECT_EQ(*full_r, fixed_buf.Span().size());
        EXPECT_EQ(fixed_buf.Span()[0], std::byte{'W'});
        EXPECT_EQ(fixed_buf.Span().back(), std::byte{'W'});

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path.c_str());
    });
    io.RunUntilDone();
}

TEST(IOCorrectnessTest, SleepForAccuracy) {
    IoOptions opts;
    IO io{0, opts};
    (void)io.Spawn([](IO& fio) noexcept {
        auto start = std::chrono::steady_clock::now();
        auto res = fio.SleepForNs(50ms);
        ASSERT_TRUE(res.has_value());
        auto end = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);
        EXPECT_GE(elapsed.count(), 40);
        EXPECT_LE(elapsed.count(), 200);
    });
    io.RunUntilDone();
}

// Invalid offsets and zero-sized regions are rejected with EINVAL.
TEST(IOCorrectnessTest, FixedBufferRangeOutsideTheSlotIsRejected) {
    FixedBufferPool pool(4096, 1);
    IO io{0, IoOptions{}};
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    ASSERT_TRUE(io.RegisterBuffers(iovs).has_value());

    (void)io.Spawn([&pool](IO& fio) noexcept {
        auto file_path = std::filesystem::temp_directory_path() / "tinyio_test_fixed_range.txt";
        auto fd_res = fio.Open(file_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        auto buf_res = pool.Take();
        ASSERT_TRUE(buf_res.has_value());
        auto& fixed_buf = *buf_res;

        // A zero-length region is rejected with EINVAL.
        FixedRegion empty_region{
            .data = fixed_buf.Span().data(),
            .size = 0,
            .buf_index = 0,
        };
        auto zero_write = fio.Write(fd, empty_region, 0);
        ASSERT_FALSE(zero_write.has_value());
        EXPECT_EQ(zero_write.error().Value(), EINVAL);

        auto zero_read = fio.Read(fd, empty_region, 0);
        ASSERT_FALSE(zero_read.has_value());
        EXPECT_EQ(zero_read.error().Value(), EINVAL);

        // Negative file_offset < -1 is rejected with EINVAL for both buffers and regions.
        auto neg_buf_read = fio.Read(fd, fixed_buf, -2);
        ASSERT_FALSE(neg_buf_read.has_value());
        EXPECT_EQ(neg_buf_read.error().Value(), EINVAL);

        auto neg_reg_read = fio.Read(fd, fixed_buf.Slice(0, 16), -2);
        ASSERT_FALSE(neg_reg_read.has_value());
        EXPECT_EQ(neg_reg_read.error().Value(), EINVAL);

        auto neg_buf_write = fio.Write(fd, fixed_buf, -2);
        ASSERT_FALSE(neg_buf_write.has_value());
        EXPECT_EQ(neg_buf_write.error().Value(), EINVAL);

        auto neg_reg_write = fio.Write(fd, fixed_buf.Slice(0, 16), -2);
        ASSERT_FALSE(neg_reg_write.has_value());
        EXPECT_EQ(neg_reg_write.error().Value(), EINVAL);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path.c_str());
    });
    io.RunUntilDone();
}

TEST(IOCorrectnessTest, TryMacroPreservesLvalueResult) {
    auto helper = [](const Result<std::string>& lvalue_res) -> Result<std::string> {
        TRY(copy_val, lvalue_res);
        return copy_val;
    };

    Result<std::string> orig = std::string("preserved_lvalue_string_longer_than_sso");
    auto out = helper(orig);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(*out, "preserved_lvalue_string_longer_than_sso");
    EXPECT_EQ(*orig, "preserved_lvalue_string_longer_than_sso");
}

// The destructor does not run when the constructor throws, so a failed
// initialization has to clean up after itself and leak nothing. Run in a
// child: pinning RLIMIT_NOFILE to the process's current fd count makes
// io_uring_queue_init_params fail with EMFILE (the ring setup syscall
// allocates a descriptor), and the constructor must throw without having
// consumed any.
TEST(IOCorrectnessTest, FailedInitThrowsAndLeaksNoFds) {
#if TINYIO_ASAN_ENABLED
    // ASan's runtime opens a pipe of its own while the exception is thrown;
    // with no descriptor to spare it fails its internal CHECK and exits.
    GTEST_SKIP() << "needs fd headroom the ASan runtime takes; covered by dev/tsan/release";
#endif
    const auto construct_with_no_fd_headroom = [] {
        const auto open_fds = [] {
            return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                                 std::filesystem::directory_iterator{});
        };
        const auto count = static_cast<rlim_t>(open_fds());
        const rlimit limit{.rlim_cur = count, .rlim_max = count};
        if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) {
            std::_Exit(2);
        }

        IoOptions opts;
        const auto before = open_fds();
        bool threw = false;
        try {
            IO io{0, opts};
        } catch (const std::system_error&) {
            threw = true;
        }
        std::_Exit(threw && open_fds() == before ? 0 : 1);
    };

    EXPECT_EXIT(construct_with_no_fd_headroom(), ::testing::ExitedWithCode(0), "");
}

TEST(IOCorrectnessTest, TcpAcceptEcho) {
    IoOptions opts;
    IO io{0, opts};

    auto server_fd_res = TcpListener::Bind(0, "127.0.0.1");
    ASSERT_TRUE(server_fd_res.has_value());
    UniqueFd server_fd = std::move(*server_fd_res);

    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    if (getsockname(server_fd.Get(), reinterpret_cast<sockaddr*>(&sin), &len) == -1) {
        FAIL() << "getsockname failed";
    }
    int port = ntohs(sin.sin_port);

    std::stop_source stop_source;

    // The server fiber accepts, then hands the connection to its own fiber.
    (void)io.Spawn([server_fd = std::move(server_fd)](IO& fio) mutable noexcept {
        auto client_fd_res = fio.Accept(server_fd);
        ASSERT_TRUE(client_fd_res.has_value());
        (void)fio.Spawn([client_fd = std::move(*client_fd_res)](IO& client_fio) mutable noexcept {
            std::array<char, 128> buf{};
            const iovec riov = MakeIov(buf.data(), buf.size());
            auto read_res = client_fio.Recv(client_fd, std::span{&riov, 1});
            if (read_res.has_value() && *read_res > 0) {
                (void)SendAll(client_fio, client_fd, buf.data(), *read_res);
            }
            (void)client_fio.Close(std::move(client_fd));
        });
    });

    (void)io.Spawn([port, stop_source](IO& fio) mutable noexcept {
        UniqueFd client_fd(socket(AF_INET, SOCK_STREAM, 0));
        auto addr_res = SocketAddress::V4(static_cast<std::uint16_t>(port), "127.0.0.1");
        ASSERT_TRUE(addr_res.has_value());
        SocketAddress addr = std::move(*addr_res);
        auto conn_res = fio.Connect(client_fd, addr);
        ASSERT_TRUE(conn_res.has_value());

        std::string_view test_data = "Echo this!";
        auto write_res = SendAll(fio, client_fd, test_data.data(), test_data.size());
        ASSERT_TRUE(write_res.has_value());

        std::array<char, 128> buf{};
        const iovec riov = MakeIov(buf.data(), buf.size());
        auto read_res = fio.Recv(client_fd, std::span{&riov, 1});
        ASSERT_TRUE(read_res.has_value());
        EXPECT_EQ(std::string_view(buf.data(), *read_res), test_data);
        (void)fio.Close(std::move(client_fd));

        (void)stop_source.request_stop();
    });

    io.Run(stop_source.get_token());
}

namespace {

std::uint16_t BoundPort(const UniqueFd& fd) {
    sockaddr_in sin{};
    socklen_t len = sizeof(sin);
    if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&sin), &len) != 0) {
        return 0;
    }
    return ntohs(sin.sin_port);
}

bool HasReusePort(const UniqueFd& fd) {
    int value = 0;
    socklen_t len = sizeof(value);
    return ::getsockopt(fd.Get(), SOL_SOCKET, SO_REUSEPORT, &value, &len) == 0 && value != 0;
}

}  // namespace

TEST(IOCorrectnessTest, BindDoesNotSharePort) {
    auto first = TcpListener::Bind(0, "127.0.0.1");
    ASSERT_TRUE(first.has_value());
    EXPECT_FALSE(HasReusePort(*first));
    const std::uint16_t port = BoundPort(*first);
    ASSERT_NE(port, 0);

    // A second listener on a port already in use must fail, whichever way it
    // asks: the first one never agreed to share.
    auto second = TcpListener::Bind(port, "127.0.0.1");
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), std::errc::address_in_use);

    auto shared = TcpListener::BindShared(port, "127.0.0.1");
    ASSERT_FALSE(shared.has_value());
    EXPECT_EQ(shared.error(), std::errc::address_in_use);
}

TEST(IOCorrectnessTest, BindSharedSharesPort) {
    auto first = TcpListener::BindShared(0, "127.0.0.1");
    ASSERT_TRUE(first.has_value());
    EXPECT_TRUE(HasReusePort(*first));
    const std::uint16_t port = BoundPort(*first);
    ASSERT_NE(port, 0);

    auto second = TcpListener::BindShared(port, "127.0.0.1");
    ASSERT_TRUE(second.has_value()) << second.error().Message();
    EXPECT_EQ(BoundPort(*second), port);

    // A plain Bind() still cannot join the shared port.
    auto plain = TcpListener::Bind(port, "127.0.0.1");
    ASSERT_FALSE(plain.has_value());
    EXPECT_EQ(plain.error(), std::errc::address_in_use);
}

TEST(IOCorrectnessTest, MaxTimeoutDoesNotOverflowAndExpireImmediately) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd(sv[0]);
    UniqueFd wfd(sv[1]);

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = Error::FailErrno(EINVAL, "uninitialized");
    std::array<std::byte, 8> buf{};

    (void)io.Spawn([&](IO& fio) noexcept {
        const iovec riov = MakeIov(buf.data(), buf.size());
        recv_res = fio.Timeout(std::chrono::nanoseconds::max()).Recv(rfd, std::span{&riov, 1});
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        (void)fio.SleepForNs(30ms);
        const std::array<std::byte, 2> msg{std::byte{'o'}, std::byte{'k'}};
        const iovec wiov = MakeIov(msg.data(), msg.size());
        (void)fio.Send(wfd, std::span{&wiov, 1});
    });

    io.RunUntilDone();
    ASSERT_TRUE(recv_res.has_value());
    EXPECT_EQ(*recv_res, 2u);
}

TEST(IOCorrectnessTest, PinToCpuOutOfRangeDoesNotCrash) {
    IoOptions opts;
    opts.worker_cpu_affinity = {CPU_SETSIZE + 5};
    IO io{0, opts};
    bool ran = false;
    (void)io.Spawn([&](IO&) noexcept { ran = true; });
    io.RunUntilDone();
    EXPECT_TRUE(ran);
}

TEST(IOCorrectnessTest, ErrorCompactAndInterop) {
    Error ok;
    EXPECT_FALSE(static_cast<bool>(ok));
    EXPECT_EQ(ok.Value(), 0);
    EXPECT_EQ(ok.Context(), "");

    const Error e1 = Error::FromErrno(EINVAL, "open");
    EXPECT_TRUE(static_cast<bool>(e1));
    EXPECT_EQ(e1.Value(), EINVAL);
    EXPECT_EQ(e1.Context(), "open");
    EXPECT_EQ(e1, std::errc::invalid_argument);
    EXPECT_EQ(e1, std::make_error_code(std::errc::invalid_argument));
    EXPECT_EQ(e1.ErrorCode(), std::make_error_code(std::errc::invalid_argument));
    EXPECT_EQ(e1.Message(), std::generic_category().message(EINVAL));

    const Error e2 = Error::FromErrc(std::errc::invalid_argument, nullptr);
    EXPECT_EQ(e2.Context(), "");
    EXPECT_EQ(e1, e2);

    std::ostringstream oss;
    oss << e1;
    const std::string formatted = std::format("{}", e1);
    EXPECT_EQ(oss.str(), formatted);
    EXPECT_NE(formatted.find("[open]"), std::string::npos);

    EXPECT_EQ(e1, EINVAL);
    EXPECT_EQ(EINVAL, e1);
    EXPECT_NE(e1, EBUSY);

    constexpr Error ce = Error::FromErrno(EINVAL, "open");
    static_assert(static_cast<bool>(ce));
    static_assert(ce.Value() == EINVAL);
    static_assert(ce.Context() == "open");
    static_assert(ce == EINVAL);
    static_assert(ce == std::errc::invalid_argument);
}

TEST(IOCorrectnessTest, SetSocketOptionAndOptions) {
    UniqueFd sock{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    ASSERT_TRUE(sock.Valid());
    ASSERT_TRUE(static_cast<bool>(sock));

    auto r1 = SetSocketOption(sock, sock_opt::NoDelay{true});
    EXPECT_TRUE(r1.has_value());

    auto r2 = SetSocketOptions(sock, sock_opt::ReuseAddr{true}, sock_opt::NonBlocking{true});
    EXPECT_TRUE(r2.has_value());

    const UniqueFd invalid;
    auto r3 = SetSocketOptions(invalid, sock_opt::ReuseAddr{true}, sock_opt::NoDelay{true});
    ASSERT_FALSE(r3.has_value());
    EXPECT_EQ(r3.error().Value(), EBADF);
}

TEST(IOCorrectnessTest, RecvSendRoundtripAndEpipe) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd a{sv[0]};
    UniqueFd b{sv[1]};

    IO io{0, IoOptions{}};
    Result<void> send_res;
    Result<void> recv_res;
    Result<uint32_t> eof_res = 1u;
    Result<uint32_t> epipe_res = 0u;
    Result<uint32_t> epipe_flags_res = 0u;
    std::string received(128 * 1024, '\0');

    (void)io.Spawn([&](IO& fio) noexcept {
        std::string payload(128 * 1024, 'x');
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>('A' + (i % 26));
        }
        send_res = SendAll(fio, a, payload.data(), payload.size());
        (void)fio.Close(std::move(a));
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        recv_res = RecvExact(fio, b, received.data(), received.size());
        // Peer closed after payload, so the next Recv must return 0 (EOF).
        std::array<std::byte, 4> tmp{};
        const iovec riov = MakeIov(tmp.data(), tmp.size());
        eof_res = fio.Recv(b, std::span{&riov, 1});
    });

    io.RunUntilDone();
    ASSERT_TRUE(send_res.has_value());
    ASSERT_TRUE(recv_res.has_value());
    EXPECT_EQ(received.front(), 'A');
    EXPECT_EQ(received.back(), static_cast<char>('A' + ((128 * 1024 - 1) % 26)));
    ASSERT_TRUE(eof_res.has_value());
    EXPECT_EQ(*eof_res, 0u);

    // Send on a socket whose peer closed fails cleanly with EPIPE (MSG_NOSIGNAL
    // prevents SIGPIPE process termination). Passing other flags must not drop
    // MSG_NOSIGNAL: without it the second Send would kill the test process.
    std::array<int, 2> sv2{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv2.data()), 0);
    UniqueFd writer{sv2[0]};
    UniqueFd closed_reader{sv2[1]};
    closed_reader.Reset();

    (void)io.Spawn([&](IO& fio) noexcept {
        const std::array<std::byte, 4> msg{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        const iovec wiov = MakeIov(msg.data(), msg.size());
        epipe_res = fio.Send(writer, std::span{&wiov, 1});
        epipe_flags_res = fio.Send(writer, std::span{&wiov, 1}, MSG_DONTWAIT);
    });
    io.RunUntilDone();
    ASSERT_FALSE(epipe_res.has_value());
    EXPECT_EQ(epipe_res.error().Value(), EPIPE);
    ASSERT_FALSE(epipe_flags_res.has_value());
    EXPECT_EQ(epipe_flags_res.error().Value(), EPIPE);
}

TEST(IOCorrectnessTest, RecvAndSendEnforceCumulativeTimeout) {
    // 1. Recv loop cumulative timeout
    {
        std::array<int, 2> sv{-1, -1};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()),
                  0);
        UniqueFd rfd{sv[0]};
        UniqueFd wfd{sv[1]};

        IO io{0, IoOptions{}};
        bool reader_done = false;
        Result<void> recv_res;

        (void)io.Spawn([&](IO& fio) noexcept {
            std::array<std::byte, 6> buf{};
            recv_res = RecvExact(fio.Timeout(150ms), rfd, buf.data(), buf.size());
            reader_done = true;
        });

        (void)io.Spawn([&](IO& fio) noexcept {
            const std::byte b{0x24};
            const iovec wiov = MakeIov(&b, 1);
            for (int i = 0; i < 6 && !reader_done; ++i) {
                (void)fio.SleepForNs(80ms);
                if (reader_done) {
                    break;
                }
                if (!fio.Send(wfd, std::span{&wiov, 1})) {
                    break;
                }
            }
        });

        io.RunUntilDone();
        ASSERT_FALSE(recv_res.has_value());
        EXPECT_EQ(recv_res.error().Value(), ETIMEDOUT);
    }

    // 2. Send loop cumulative timeout
    {
        std::array<int, 2> sv{-1, -1};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()),
                  0);
        UniqueFd rfd{sv[0]};
        UniqueFd wfd{sv[1]};

        ASSERT_TRUE(SetSocketOption(wfd, sock_opt::SendBuffer{4096}).has_value());
        ASSERT_TRUE(SetSocketOption(rfd, sock_opt::RecvBuffer{4096}).has_value());
        int sndbuf = 0;
        socklen_t optlen = sizeof(sndbuf);
        ASSERT_EQ(::getsockopt(wfd.Get(), SOL_SOCKET, SO_SNDBUF, &sndbuf, &optlen), 0);
        const size_t chunk = std::max<size_t>(4096, static_cast<size_t>(sndbuf));

        IO io{0, IoOptions{}};
        bool writer_done = false;
        Result<void> send_res;
        std::vector<std::byte> payload(16 * chunk, std::byte{0x5a});

        (void)io.Spawn([&](IO& fio) noexcept {
            send_res = SendAll(fio.Timeout(150ms), wfd, payload.data(), payload.size());
            writer_done = true;
        });

        (void)io.Spawn([&](IO& fio) noexcept {
            std::vector<std::byte> sink(chunk);
            const iovec riov = MakeIov(sink.data(), sink.size());
            while (!writer_done) {
                (void)fio.SleepForNs(40ms);
                if (writer_done) {
                    break;
                }
                (void)fio.Timeout(100ms).Recv(rfd, std::span{&riov, 1});
            }
        });

        io.RunUntilDone();
        ASSERT_FALSE(send_res.has_value());
        EXPECT_EQ(send_res.error().Value(), ETIMEDOUT);
    }
}

namespace {

template <typename T>
concept HasRead = requires(T t, const UniqueFd& fd, FixedBuffer& b) { t.Read(fd, b); };
template <typename T>
concept HasWrite = requires(T t, const UniqueFd& fd, const FixedBuffer& b) { t.Write(fd, b); };
template <typename T>
concept HasFsync = requires(T t, const UniqueFd& fd) { t.Fsync(fd); };

static_assert(!HasRead<Timed>);
static_assert(!HasWrite<Timed>);
static_assert(!HasFsync<Timed>);

}  // namespace

TEST(IOCorrectnessTest, TimedHandleSharedDeadlineAcrossCalls) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<void> first_res;
    Result<void> second_res;
    bool expired_after = false;
    std::chrono::nanoseconds rem_after{1};
    std::chrono::milliseconds elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        const auto t0 = std::chrono::steady_clock::now();
        auto t = fio.Timeout(150ms);
        std::array<std::byte, 4> hdr{};
        std::array<std::byte, 4> body{};
        first_res = RecvExact(t, rfd, hdr.data(), hdr.size());
        second_res = RecvExact(t, rfd, body.data(), body.size());
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);
        expired_after = t.Expired();
        rem_after = t.Remaining();
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        const std::array<std::byte, 4> hdr{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        (void)fio.SleepForNs(50ms);
        (void)SendAll(fio, wfd, hdr.data(), hdr.size());
        // Stall: never send the body.
        (void)fio.SleepForNs(250ms);
    });

    io.RunUntilDone();
    EXPECT_TRUE(first_res.has_value());
    ASSERT_FALSE(second_res.has_value());
    EXPECT_EQ(second_res.error().Value(), ETIMEDOUT);
    EXPECT_TRUE(expired_after);
    EXPECT_EQ(rem_after, std::chrono::nanoseconds::zero());
    EXPECT_GE(elapsed.count(), 120);
    EXPECT_LT(elapsed.count(), 260);
}

TEST(IOCorrectnessTest, ExpiredHandleFailsFastWithoutSubmitting) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    const std::array<std::byte, 4> payload{std::byte{'a'}, std::byte{'b'}, std::byte{'c'},
                                           std::byte{'d'}};
    ASSERT_EQ(::send(wfd.Get(), payload.data(), payload.size(), 0), 4);

    IO io{0, IoOptions{}};
    Result<uint32_t> zero_res = 0u;
    Result<uint32_t> neg_res = 0u;
    Result<uint32_t> epoch_res = 0u;
    Result<uint32_t> empty_res = 0u;
    Result<uint32_t> untimed_res = 0u;
    std::array<std::byte, 4> buf{};
    std::chrono::microseconds fast_elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        const iovec riov = MakeIov(buf.data(), buf.size());
        const auto t0 = std::chrono::steady_clock::now();
        zero_res = fio.Timeout(0ns).Recv(rfd, std::span{&riov, 1});
        neg_res = fio.Timeout(-5ms).Recv(rfd, std::span{&riov, 1});
        epoch_res =
            fio.Deadline(std::chrono::steady_clock::time_point{}).Recv(rfd, std::span{&riov, 1});
        empty_res = fio.Timeout(0ns).Recv(rfd, {});
        fast_elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0);

        // Data must still be intact in the socket because nothing was submitted.
        untimed_res = fio.Recv(rfd, std::span{&riov, 1});
    });

    io.RunUntilDone();
    ASSERT_FALSE(zero_res.has_value());
    EXPECT_EQ(zero_res.error().Value(), ETIMEDOUT);
    ASSERT_FALSE(neg_res.has_value());
    EXPECT_EQ(neg_res.error().Value(), ETIMEDOUT);
    ASSERT_FALSE(epoch_res.has_value());
    EXPECT_EQ(epoch_res.error().Value(), ETIMEDOUT);
    ASSERT_FALSE(empty_res.has_value());
    EXPECT_EQ(empty_res.error().Value(), ETIMEDOUT);
    EXPECT_LT(fast_elapsed.count(), 5000);

    ASSERT_TRUE(untimed_res.has_value());
    EXPECT_EQ(*untimed_res, 4u);
    EXPECT_EQ(buf, payload);
}

TEST(IOCorrectnessTest, OneMsTimerPrecision) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = 0u;
    std::chrono::milliseconds elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const iovec riov = MakeIov(buf.data(), buf.size());
        const auto t0 = std::chrono::steady_clock::now();
        recv_res = fio.Timeout(20ms).Recv(rfd, std::span{&riov, 1});
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);
    });

    io.RunUntilDone();
    ASSERT_FALSE(recv_res.has_value());
    EXPECT_EQ(recv_res.error().Value(), ETIMEDOUT);
    EXPECT_GE(elapsed.count(), 15);
    EXPECT_LT(elapsed.count(), 55);
}

TEST(IOCorrectnessTest, TimedHandleTightening) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> tight_res = 0u;
    Result<uint32_t> loose_res = 0u;
    std::chrono::milliseconds tight_ms{0};
    std::chrono::milliseconds loose_ms{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const iovec riov = MakeIov(buf.data(), buf.size());
        const auto t0 = std::chrono::steady_clock::now();
        tight_res = fio.Timeout(5s).Timeout(50ms).Recv(rfd, std::span{&riov, 1});
        const auto t1 = std::chrono::steady_clock::now();
        loose_res = fio.Timeout(100ms).Timeout(10s).Recv(rfd, std::span{&riov, 1});
        const auto t2 = std::chrono::steady_clock::now();
        tight_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0);
        loose_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1);
    });

    io.RunUntilDone();
    ASSERT_FALSE(tight_res.has_value());
    EXPECT_EQ(tight_res.error().Value(), ETIMEDOUT);
    EXPECT_GE(tight_ms.count(), 35);
    EXPECT_LT(tight_ms.count(), 150);

    ASSERT_FALSE(loose_res.has_value());
    EXPECT_EQ(loose_res.error().Value(), ETIMEDOUT);
    EXPECT_GE(loose_ms.count(), 80);
    EXPECT_LT(loose_ms.count(), 250);
}

TEST(IOCorrectnessTest, DeadlineWithSteadyClock) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = 0u;
    std::chrono::milliseconds elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const iovec riov = MakeIov(buf.data(), buf.size());
        const auto t0 = std::chrono::steady_clock::now();
        recv_res = fio.Deadline(t0 + 30ms).Recv(rfd, std::span{&riov, 1});
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);
    });

    io.RunUntilDone();
    ASSERT_FALSE(recv_res.has_value());
    EXPECT_EQ(recv_res.error().Value(), ETIMEDOUT);
    EXPECT_GE(elapsed.count(), 20);
    EXPECT_LT(elapsed.count(), 120);
}

TEST(IOCorrectnessTest, TimedOutRecvDoesNotHoldUpRunUntilDone) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = 0u;

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const iovec riov = MakeIov(buf.data(), buf.size());
        recv_res = fio.Timeout(20ms).Recv(rfd, std::span{&riov, 1});
    });

    const auto t0 = std::chrono::steady_clock::now();
    io.RunUntilDone();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);

    ASSERT_FALSE(recv_res.has_value());
    EXPECT_EQ(recv_res.error().Value(), ETIMEDOUT);
    EXPECT_LT(elapsed.count(), 120);
}

TEST(IOCorrectnessTest, VectoredScatterGatherSendRecv) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd a{sv[0]};
    UniqueFd b{sv[1]};

    IO io{0, IoOptions{}};
    constexpr std::string_view k_hdr = "HEAD:";
    constexpr std::string_view k_body = "scatter-gather-payload";
    Result<uint32_t> send_res = 0u;
    Result<uint32_t> empty_send = 1u;
    Result<uint32_t> empty_recv = 1u;

    std::array<char, 5> p1{};
    std::array<char, 8> p2{};
    std::array<char, 14> p3{};
    size_t total_recvd = 0;

    (void)io.Spawn([&](IO& fio) noexcept {
        empty_send = fio.Send(a, {});
        const std::array<iovec, 2> send_iovs{
            MakeIov(k_hdr.data(), k_hdr.size()),
            MakeIov(k_body.data(), k_body.size()),
        };
        send_res = fio.Send(a, send_iovs);
        (void)fio.Close(std::move(a));
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        empty_recv = fio.Recv(b, {});
        std::array<iovec, 3> recv_iovs{
            MakeIov(p1.data(), p1.size()),
            MakeIov(p2.data(), p2.size()),
            MakeIov(p3.data(), p3.size()),
        };
        size_t idx = 0;
        while (idx < recv_iovs.size()) {
            auto r = fio.Recv(b, std::span{recv_iovs}.subspan(idx));
            ASSERT_TRUE(r.has_value());
            if (*r == 0) {
                break;
            }
            total_recvd += *r;
            size_t adv = *r;
            while (idx < recv_iovs.size() && adv >= recv_iovs[idx].iov_len) {
                adv -= recv_iovs[idx].iov_len;
                ++idx;
            }
            if (idx < recv_iovs.size() && adv > 0) {
                recv_iovs[idx].iov_base = static_cast<std::byte*>(recv_iovs[idx].iov_base) + adv;
                recv_iovs[idx].iov_len -= adv;
            }
        }
    });

    io.RunUntilDone();
    ASSERT_TRUE(empty_send.has_value());
    EXPECT_EQ(*empty_send, 0u);
    ASSERT_TRUE(empty_recv.has_value());
    EXPECT_EQ(*empty_recv, 0u);
    ASSERT_TRUE(send_res.has_value());
    EXPECT_EQ(*send_res, k_hdr.size() + k_body.size());
    EXPECT_EQ(total_recvd, k_hdr.size() + k_body.size());
    EXPECT_EQ(std::string_view(p1.data(), p1.size()), "HEAD:");
    EXPECT_EQ(std::string_view(p2.data(), p2.size()), "scatter-");
    EXPECT_EQ(std::string_view(p3.data(), p3.size()), "gather-payload");
}

TEST(IOCorrectnessTest, SocketRecvSendValidation) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> over_recv = 0u;
    Result<uint32_t> over_send = 0u;
    Result<uint32_t> neg_flag_recv = 0u;
    Result<uint32_t> neg_flag_send = 0u;

    (void)io.Spawn([&](IO& fio) noexcept {
        std::vector<iovec> too_many(static_cast<size_t>(IOV_MAX) + 1);
        over_recv = fio.Recv(rfd, too_many);
        over_send = fio.Send(wfd, too_many);
        neg_flag_recv = fio.Recv(rfd, {}, -1);
        neg_flag_send = fio.Send(wfd, {}, -1);
    });

    io.RunUntilDone();
    ASSERT_FALSE(over_recv.has_value());
    EXPECT_EQ(over_recv.error().Value(), EINVAL);
    ASSERT_FALSE(over_send.has_value());
    EXPECT_EQ(over_send.error().Value(), EINVAL);
    ASSERT_FALSE(neg_flag_recv.has_value());
    EXPECT_EQ(neg_flag_recv.error().Value(), EINVAL);
    ASSERT_FALSE(neg_flag_send.has_value());
    EXPECT_EQ(neg_flag_send.error().Value(), EINVAL);
}

TEST(IOCorrectnessTest, MetadataOpsNullPathAndRenameNoReplace) {
    IO io{0, IoOptions{}};
    const auto dir = std::filesystem::temp_directory_path();
    const auto path_a = dir / "tinyio_meta_a.txt";
    const auto path_b = dir / "tinyio_meta_b.txt";

    Result<UniqueFd> null_open = UniqueFd{};
    Result<struct statx> null_statx;
    Result<void> null_remove;
    Result<void> null_rename_from;
    Result<void> null_rename_to;
    Result<void> null_rename_both;

    Result<struct statx> stat_a;
    Result<void> noreplace_res;
    Result<void> rename_res;
    Result<struct statx> stat_a_after;
    Result<void> remove_res;

    (void)io.Spawn([&](IO& fio) noexcept {
        null_open = fio.Open(nullptr, O_RDONLY);
        null_statx = fio.Statx(nullptr, STATX_SIZE);
        null_remove = fio.Remove(nullptr);
        null_rename_from = fio.Rename(nullptr, path_b.c_str());
        null_rename_to = fio.Rename(path_a.c_str(), nullptr);
        null_rename_both = fio.Rename(nullptr, nullptr);

        auto fa = fio.Open(path_a.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fa.has_value());
        auto fb = fio.Open(path_b.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fb.has_value());
        (void)fio.Close(std::move(*fa));
        (void)fio.Close(std::move(*fb));

        stat_a = fio.Statx(path_a.c_str(), STATX_SIZE);
        noreplace_res = fio.Rename(path_a.c_str(), path_b.c_str(), RENAME_NOREPLACE);
        rename_res = fio.Rename(path_a.c_str(), path_b.c_str());
        stat_a_after = fio.Statx(path_a.c_str(), STATX_SIZE);
        remove_res = fio.Remove(path_b.c_str());
    });

    io.RunUntilDone();
    ASSERT_FALSE(null_open.has_value());
    EXPECT_EQ(null_open.error().Value(), EINVAL);
    ASSERT_FALSE(null_statx.has_value());
    EXPECT_EQ(null_statx.error().Value(), EINVAL);
    ASSERT_FALSE(null_remove.has_value());
    EXPECT_EQ(null_remove.error().Value(), EINVAL);
    ASSERT_FALSE(null_rename_from.has_value());
    EXPECT_EQ(null_rename_from.error().Value(), EINVAL);
    ASSERT_FALSE(null_rename_to.has_value());
    EXPECT_EQ(null_rename_to.error().Value(), EINVAL);
    ASSERT_FALSE(null_rename_both.has_value());
    EXPECT_EQ(null_rename_both.error().Value(), EINVAL);

    ASSERT_TRUE(stat_a.has_value());
    EXPECT_NE(stat_a->stx_mask & STATX_SIZE, 0u);
    EXPECT_EQ(stat_a->stx_size, 0u);
    ASSERT_FALSE(noreplace_res.has_value());
    EXPECT_EQ(noreplace_res.error().Value(), EEXIST);
    EXPECT_TRUE(rename_res.has_value());
    ASSERT_FALSE(stat_a_after.has_value());
    EXPECT_EQ(stat_a_after.error().Value(), ENOENT);
    EXPECT_TRUE(remove_res.has_value());
}

TEST(IOCorrectnessTest, ZeroMaxInflightOpsThrowsInvalidArgument) {
    IoOptions opts;
    opts.max_inflight_ops = 0;
    EXPECT_THROW({ IO io(0, opts); }, std::invalid_argument);
}

TEST(IOCorrectnessTest, MaxInflightOpsEnforcesCapAndDecouplesFromSqEntries) {
    // 1. max_inflight_ops < sq_entries: 3rd concurrent op returns EBUSY, then recovers.
    {
        std::array<UniqueFd, 3> rfds;
        std::array<UniqueFd, 3> wfds;
        for (size_t i = 0; i < 3; ++i) {
            std::array<int, 2> sv{-1, -1};
            ASSERT_EQ(
                ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
            rfds[i] = UniqueFd{sv[0]};
            wfds[i] = UniqueFd{sv[1]};
        }

        IoOptions opts;
        opts.sq_entries = 64;
        opts.max_inflight_ops = 2;
        IO io{0, opts};

        size_t completed = 0;
        Result<uint32_t> third_while_full = 0u;
        Result<uint32_t> third_after_release = 0u;

        for (size_t i = 0; i < 2; ++i) {
            (void)io.Spawn([&, i](IO& fio) noexcept {
                std::byte b{};
                const iovec riov = MakeIov(&b, 1);
                auto r = fio.Recv(rfds[i], std::span{&riov, 1});
                EXPECT_TRUE(r.has_value());
                ++completed;
            });
        }

        (void)io.Spawn([&](IO& fio) noexcept {
            std::byte b{};
            const iovec riov = MakeIov(&b, 1);
            // Both OpRegistry slots are held by the two parked Recv fibers.
            third_while_full = fio.Recv(rfds[2], std::span{&riov, 1});

            const char wake = 'x';
            ASSERT_EQ(::send(wfds[0].Get(), &wake, 1, 0), 1);
            ASSERT_EQ(::send(wfds[1].Get(), &wake, 1, 0), 1);
            while (completed < 2) {
                (void)fio.Yield();
            }

            ASSERT_EQ(::send(wfds[2].Get(), &wake, 1, 0), 1);
            third_after_release = fio.Recv(rfds[2], std::span{&riov, 1});
        });

        io.RunUntilDone();
        EXPECT_EQ(completed, 2u);
        ASSERT_FALSE(third_while_full.has_value());
        EXPECT_EQ(third_while_full.error().Value(), EBUSY);
        ASSERT_TRUE(third_after_release.has_value());
        EXPECT_EQ(*third_after_release, 1u);
    }

    // 2. max_inflight_ops > sq_entries: more ops stay in flight across ticks than fit in SQ.
    {
        constexpr size_t k_ops = 20;
        std::array<UniqueFd, k_ops> rfds;
        std::array<UniqueFd, k_ops> wfds;
        for (size_t i = 0; i < k_ops; ++i) {
            std::array<int, 2> sv{-1, -1};
            ASSERT_EQ(
                ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
            rfds[i] = UniqueFd{sv[0]};
            wfds[i] = UniqueFd{sv[1]};
        }

        IoOptions opts;
        opts.sq_entries = 8;
        opts.batch_max_size = 4;
        opts.max_inflight_ops = 32;
        IO io{0, opts};

        size_t entering_recv = 0;
        size_t succeeded = 0;
        for (size_t i = 0; i < k_ops; ++i) {
            (void)io.Spawn([&, i](IO& fio) noexcept {
                ++entering_recv;
                std::byte b{};
                const iovec riov = MakeIov(&b, 1);
                if (auto r = fio.Recv(rfds[i], std::span{&riov, 1}); r && *r == 1u) {
                    ++succeeded;
                }
            });
        }

        (void)io.Spawn([&](IO& fio) noexcept {
            while (entering_recv < k_ops) {
                (void)fio.Yield();
            }
            const char wake = 'y';
            for (size_t i = 0; i < k_ops; ++i) {
                ASSERT_EQ(::send(wfds[i].Get(), &wake, 1, 0), 1);
            }
        });

        io.RunUntilDone();
        EXPECT_EQ(succeeded, k_ops);
    }
}

TEST(IOCorrectnessTest, TimeoutOutsideTickNeverLatchesStaleClock) {
    std::array<int, 2> sv{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv.data()), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};

    // 1. Pre-run: creating a Timed handle before RunUntilDone() must not freeze
    //    NowNs() across wall-clock time elapsed before the loop starts.
    const auto early = io.Timeout(30ms);
    EXPECT_FALSE(early.Expired());
    std::this_thread::sleep_for(60ms);
    EXPECT_TRUE(early.Expired());
    EXPECT_EQ(early.Remaining(), std::chrono::nanoseconds::zero());

    const auto fresh = io.Timeout(120ms);
    EXPECT_FALSE(fresh.Expired());
    Result<uint32_t> first_recv = 0u;
    std::array<std::byte, 2> buf{};

    (void)io.Spawn([&](IO&) noexcept {
        const iovec riov = MakeIov(buf.data(), buf.size());
        first_recv = fresh.Recv(rfd, std::span{&riov, 1});
    });
    (void)io.Spawn([&](IO& fio) noexcept {
        (void)fio.SleepForNs(15ms);
        const std::array<std::byte, 2> msg{std::byte{'o'}, std::byte{'k'}};
        const iovec wiov = MakeIov(msg.data(), msg.size());
        (void)fio.Send(wfd, std::span{&wiov, 1});
    });

    io.RunUntilDone();
    ASSERT_TRUE(first_recv.has_value());
    EXPECT_EQ(*first_recv, 2u);

    // 2. Between RunUntilDone() calls: after a phase that expires a timer and
    //    returns, sleeping on the thread must not poison the next phase's
    //    io.Timeout() with a stale timestamp.
    (void)io.Spawn([&](IO& fio) noexcept {
        std::byte b{};
        const iovec riov = MakeIov(&b, 1);
        (void)fio.Timeout(15ms).Recv(rfd, std::span{&riov, 1});
    });
    io.RunUntilDone();

    std::this_thread::sleep_for(60ms);
    const auto next_phase = io.Timeout(45ms);
    Result<uint32_t> timed_out_recv = 0u;
    const auto t0 = std::chrono::steady_clock::now();
    (void)io.Spawn([&](IO&) noexcept {
        std::byte b{};
        const iovec riov = MakeIov(&b, 1);
        timed_out_recv = next_phase.Recv(rfd, std::span{&riov, 1});
    });
    io.RunUntilDone();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);

    ASSERT_FALSE(timed_out_recv.has_value());
    EXPECT_EQ(timed_out_recv.error().Value(), ETIMEDOUT);
    EXPECT_GE(elapsed.count(), 30);
}
