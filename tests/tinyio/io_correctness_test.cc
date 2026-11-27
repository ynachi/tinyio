#include <arpa/inet.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iterator>
#include <sstream>
#include <stop_token>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

#include "tinyio/detail/sanitizer_hooks.hpp"
#include "tinyio/net/net.hpp"
#include "tinyio/net/tcp_listener.hpp"
#include "tinyio/runtime/runtime.hpp"

static_assert(sizeof(tinyio::UniqueFd) == sizeof(int));
static_assert(sizeof(tinyio::Error) == 16);

using namespace tinyio;
using namespace std::chrono_literals;

TEST(IOCorrectnessTest, FileWriteReadRoundtrip) {
    IoOptions opts;
    IO io{0, opts};
    (void)io.Spawn([](IO& fio) noexcept {
        auto file_path = std::filesystem::temp_directory_path() / "tinyio_test_file.txt";

        auto fd_res = fio.Open(file_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        std::string_view test_data = "Hello, tinyio!";
        auto write_res = fio.Write(fd, std::as_bytes(std::span(test_data)), 0);
        ASSERT_TRUE(write_res.has_value());
        EXPECT_EQ(*write_res, test_data.size());

        auto fsync_res = fio.Fsync(fd);
        EXPECT_TRUE(fsync_res.has_value());

        std::array<char, 128> buf{};
        auto read_res = fio.Read(fd, std::as_writable_bytes(std::span(buf)), 0);
        ASSERT_TRUE(read_res.has_value());
        EXPECT_EQ(*read_res, test_data.size());
        EXPECT_EQ(std::string_view(buf.data(), *read_res), test_data);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path);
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

TEST(IOCorrectnessTest, FixedBufferWriteRead) {
    IoOptions opts;
    opts.buffer_pools = {BufferPoolConfig{.slot_size = 4096, .slots = 1}};
    IO io{0, opts};

    (void)io.Spawn([](IO& fio) noexcept {
        auto file_path = std::filesystem::temp_directory_path() / "tinyio_test_fixed.txt";
        auto fd_res = fio.Open(file_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        auto buf_res = fio.TakeFixedBuffer(4096);
        ASSERT_TRUE(buf_res.has_value());
        auto& fixed_buf = *buf_res;

        std::string_view test_data = "Fixed buffer data!";
        std::memcpy(fixed_buf.Ptr(), test_data.data(), test_data.size());

        auto write_res = fio.WriteFixed(fd, fixed_buf.Slice(0, test_data.size()), 0);
        ASSERT_TRUE(write_res.has_value());
        EXPECT_EQ(*write_res, test_data.size());

        std::memset(fixed_buf.Ptr(), 0, test_data.size());

        auto read_res = fio.ReadFixed(fd, fixed_buf.Slice(0, test_data.size()), 0);
        ASSERT_TRUE(read_res.has_value());
        EXPECT_EQ(*read_res, test_data.size());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(fixed_buf.Ptr()), *read_res),
                  test_data);

        // Whole-slot overloads read/write the full buffer.
        std::memset(fixed_buf.Ptr(), 'W', fixed_buf.Size());
        auto full_w = fio.WriteFixed(fd, fixed_buf, 0);
        ASSERT_TRUE(full_w.has_value());
        EXPECT_EQ(*full_w, fixed_buf.Size());

        std::memset(fixed_buf.Ptr(), 0, fixed_buf.Size());
        auto full_r = fio.ReadFixed(fd, fixed_buf, 0);
        ASSERT_TRUE(full_r.has_value());
        EXPECT_EQ(*full_r, fixed_buf.Size());
        EXPECT_EQ(fixed_buf.Ptr()[0], std::byte{'W'});
        EXPECT_EQ(fixed_buf.Ptr()[fixed_buf.Size() - 1], std::byte{'W'});

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path);
    });
    io.RunUntilDone();
}

// Invalid offsets and zero-sized regions are rejected with EINVAL.
TEST(IOCorrectnessTest, FixedBufferRangeOutsideTheSlotIsRejected) {
    IoOptions opts;
    opts.buffer_pools = {BufferPoolConfig{.slot_size = 4096, .slots = 1}};
    IO io{0, opts};

    (void)io.Spawn([](IO& fio) noexcept {
        auto file_path = std::filesystem::temp_directory_path() / "tinyio_test_fixed_range.txt";
        auto fd_res = fio.Open(file_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        auto buf_res = fio.TakeFixedBuffer(4096);
        ASSERT_TRUE(buf_res.has_value());
        auto& fixed_buf = *buf_res;

        // A zero-length region targeting a registered pool is rejected with EINVAL.
        FixedRegion empty_region{
            .pool = fixed_buf.Pool(),
            .data = fixed_buf.Ptr(),
            .size = 0,
            .buf_index = fixed_buf.Index(),
        };
        auto zero_write = fio.WriteFixed(fd, empty_region, 0);
        ASSERT_FALSE(zero_write.has_value());
        EXPECT_EQ(zero_write.error().Value(), EINVAL);

        auto zero_read = fio.ReadFixed(fd, empty_region, 0);
        ASSERT_FALSE(zero_read.has_value());
        EXPECT_EQ(zero_read.error().Value(), EINVAL);

        // Negative file_offset < -1 is rejected with EINVAL for both buffers and regions.
        auto neg_buf_read = fio.ReadFixed(fd, fixed_buf, -2);
        ASSERT_FALSE(neg_buf_read.has_value());
        EXPECT_EQ(neg_buf_read.error().Value(), EINVAL);

        auto neg_reg_write = fio.WriteFixed(fd, fixed_buf.Slice(0, 16), -2);
        ASSERT_FALSE(neg_reg_write.has_value());
        EXPECT_EQ(neg_reg_write.error().Value(), EINVAL);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path);
    });
    io.RunUntilDone();
}

TEST(IOCorrectnessTest, WriteAllAndReadExactRoundtrip) {
    IoOptions opts;
    IO io{0, opts};

    (void)io.Spawn([](IO& fio) noexcept {
        auto file_path = std::filesystem::temp_directory_path() / "tinyio_test_exact.txt";
        auto fd_res = fio.Open(file_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        std::string_view payload = "WriteAll + ReadExact verification payload";
        auto w_res = fio.WriteAll(fd, std::as_bytes(std::span(payload)), 0);
        ASSERT_TRUE(w_res.has_value());

        std::array<char, 64> buf{};
        auto r_res =
            fio.ReadExact(fd, std::as_writable_bytes(std::span(buf).first(payload.size())), 0);
        ASSERT_TRUE(r_res.has_value());
        EXPECT_EQ(std::string_view(buf.data(), payload.size()), payload);

        // Reading past EOF fails with EIO.
        auto eof_res = fio.ReadExact(fd, std::as_writable_bytes(std::span(buf)), 0);
        ASSERT_FALSE(eof_res.has_value());
        EXPECT_EQ(eof_res.error().Value(), EIO);

        // Negative offset < -1 fails with EINVAL.
        auto bad_off = fio.Read(fd, std::as_writable_bytes(std::span(buf)), -2);
        ASSERT_FALSE(bad_off.has_value());
        EXPECT_EQ(bad_off.error().Value(), EINVAL);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path);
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
            auto read_res = client_fio.Read(client_fd, std::as_writable_bytes(std::span(buf)));
            if (read_res.has_value() && *read_res > 0) {
                (void)client_fio.Write(client_fd,
                                       std::as_bytes(std::span(buf).subspan(0, *read_res)));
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
        auto write_res = fio.Write(client_fd, std::as_bytes(std::span(test_data)));
        ASSERT_TRUE(write_res.has_value());

        std::array<char, 128> buf{};
        auto read_res = fio.Read(client_fd, std::as_writable_bytes(std::span(buf)));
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

TEST(IOCorrectnessTest, ReadExactEnforcesCumulativeTimeout) {
    int fds[2]{-1, -1};
    ASSERT_EQ(::pipe2(fds, O_NONBLOCK | O_CLOEXEC), 0);
    UniqueFd rfd(fds[0]);
    UniqueFd wfd(fds[1]);

    IO io{0, IoOptions{}};
    bool reader_done = false;
    Result<void> read_res;

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 6> buf{};
        read_res = fio.Timeout(150ms).ReadExact(rfd, buf);
        reader_done = true;
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        const std::byte b{0x42};
        for (int i = 0; i < 6 && !reader_done; ++i) {
            (void)fio.SleepForNs(80ms);
            if (reader_done) {
                break;
            }
            if (!fio.Write(wfd, std::span{&b, 1})) {
                break;
            }
        }
    });

    io.RunUntilDone();
    ASSERT_FALSE(read_res.has_value());
    EXPECT_EQ(read_res.error().Value(), ETIMEDOUT);
}

// The reader frees the whole pipe every 40 ms, so every single Write() makes
// progress well inside 150 ms: a per-call timeout never fires and the 16-pipe
// payload (~640 ms of draining) would succeed. Only a deadline shared across
// the whole WriteAll() turns it into ETIMEDOUT.
TEST(IOCorrectnessTest, WriteAllEnforcesCumulativeTimeout) {
    int fds[2]{-1, -1};
    ASSERT_EQ(::pipe2(fds, O_NONBLOCK | O_CLOEXEC), 0);
    (void)::fcntl(fds[1], F_SETPIPE_SZ, 4096);
    const int pipe_size = ::fcntl(fds[1], F_GETPIPE_SZ);
    ASSERT_GT(pipe_size, 0);
    UniqueFd rfd(fds[0]);
    UniqueFd wfd(fds[1]);

    IO io{0, IoOptions{}};
    bool writer_done = false;
    Result<void> write_res;
    std::vector<std::byte> payload(16 * static_cast<size_t>(pipe_size), std::byte{0x5a});

    (void)io.Spawn([&](IO& fio) noexcept {
        write_res = fio.Timeout(150ms).WriteAll(wfd, payload);
        writer_done = true;
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        // A pipe page is only freed once fully read, so drain a whole pipe's
        // worth each time. The read timeout keeps this fiber from waiting
        // forever on an empty pipe once the writer has given up.
        std::vector<std::byte> sink(static_cast<size_t>(pipe_size));
        while (!writer_done) {
            (void)fio.SleepForNs(40ms);
            if (writer_done) {
                break;
            }
            (void)fio.Timeout(100ms).Read(rfd, sink);
        }
    });

    io.RunUntilDone();
    ASSERT_FALSE(write_res.has_value());
    EXPECT_EQ(write_res.error().Value(), ETIMEDOUT);
}

TEST(IOCorrectnessTest, MaxTimeoutDoesNotOverflowAndExpireImmediately) {
    int fds[2]{-1, -1};
    ASSERT_EQ(::pipe2(fds, O_NONBLOCK | O_CLOEXEC), 0);
    UniqueFd rfd(fds[0]);
    UniqueFd wfd(fds[1]);

    IO io{0, IoOptions{}};
    Result<uint32_t> read_res = Error::FailErrno(EINVAL, "uninitialized");
    std::array<std::byte, 8> buf{};

    (void)io.Spawn([&](IO& fio) noexcept {
        read_res = fio.Timeout(std::chrono::nanoseconds::max()).Read(rfd, buf);
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        (void)fio.SleepForNs(30ms);
        const std::array<std::byte, 2> msg{std::byte{'o'}, std::byte{'k'}};
        (void)fio.Write(wfd, msg);
    });

    io.RunUntilDone();
    ASSERT_TRUE(read_res.has_value());
    EXPECT_EQ(*read_res, 2u);
}

TEST(IOCorrectnessTest, ReadvAndWritevRejectExcessIovecs) {
    IO io{0, IoOptions{}};
    Result<uint32_t> rv = 0u;
    Result<uint32_t> wv = 0u;

    (void)io.Spawn([&](IO& fio) noexcept {
        UniqueFd dummy;
        std::vector<iovec> iovs(static_cast<size_t>(IOV_MAX) + 1);
        rv = fio.Readv(dummy, iovs);
        wv = fio.Writev(dummy, iovs);
    });

    io.RunUntilDone();
    ASSERT_FALSE(rv.has_value());
    EXPECT_EQ(rv.error().Value(), EINVAL);
    ASSERT_FALSE(wv.has_value());
    EXPECT_EQ(wv.error().Value(), EINVAL);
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

TEST(IOCorrectnessTest, RecvSendAndRecvExactSendAllRoundtrip) {
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    UniqueFd a{sv[0]};
    UniqueFd b{sv[1]};

    IO io{0, IoOptions{}};
    Result<void> send_res;
    Result<void> recv_res;
    Result<void> peek_res;
    Result<void> eof_res;
    Result<uint32_t> epipe_res = 0u;
    Result<uint32_t> epipe_flags_res = 0u;
    std::string received(128 * 1024, '\0');

    (void)io.Spawn([&](IO& fio) noexcept {
        std::string payload(128 * 1024, 'x');
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>('A' + (i % 26));
        }
        send_res = fio.SendAll(a, std::as_bytes(std::span(payload)));
        (void)fio.Close(std::move(a));
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 4> tmp{};
        peek_res = fio.RecvExact(b, tmp, MSG_PEEK);

        recv_res = fio.RecvExact(b, std::as_writable_bytes(std::span(received)));
        // Peer closed after payload, so expecting another byte must return EIO.
        eof_res = fio.RecvExact(b, tmp);
    });

    io.RunUntilDone();
    ASSERT_TRUE(send_res.has_value());
    ASSERT_TRUE(recv_res.has_value());
    EXPECT_EQ(received.front(), 'A');
    EXPECT_EQ(received.back(), static_cast<char>('A' + ((128 * 1024 - 1) % 26)));
    ASSERT_FALSE(peek_res.has_value());
    EXPECT_EQ(peek_res.error().Value(), EINVAL);
    ASSERT_FALSE(eof_res.has_value());
    EXPECT_EQ(eof_res.error().Value(), EIO);

    // Send on a socket whose peer closed fails cleanly with EPIPE (MSG_NOSIGNAL
    // prevents SIGPIPE process termination). Passing other flags must not drop
    // MSG_NOSIGNAL: without it the second Send would kill the test process.
    int sv2[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv2), 0);
    UniqueFd writer{sv2[0]};
    UniqueFd closed_reader{sv2[1]};
    closed_reader.Reset();

    (void)io.Spawn([&](IO& fio) noexcept {
        const std::array<std::byte, 4> msg{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        epipe_res = fio.Send(writer, msg);
        epipe_flags_res = fio.Send(writer, msg, MSG_DONTWAIT);
    });
    io.RunUntilDone();
    ASSERT_FALSE(epipe_res.has_value());
    EXPECT_EQ(epipe_res.error().Value(), EPIPE);
    ASSERT_FALSE(epipe_flags_res.has_value());
    EXPECT_EQ(epipe_flags_res.error().Value(), EPIPE);
}

TEST(IOCorrectnessTest, RecvExactAndSendAllEnforceCumulativeTimeout) {
    // 1. RecvExact cumulative timeout
    {
        int sv[2]{-1, -1};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
        UniqueFd rfd{sv[0]};
        UniqueFd wfd{sv[1]};

        IO io{0, IoOptions{}};
        bool reader_done = false;
        Result<void> recv_res;

        (void)io.Spawn([&](IO& fio) noexcept {
            std::array<std::byte, 6> buf{};
            recv_res = fio.Timeout(150ms).RecvExact(rfd, buf);
            reader_done = true;
        });

        (void)io.Spawn([&](IO& fio) noexcept {
            const std::byte b{0x24};
            for (int i = 0; i < 6 && !reader_done; ++i) {
                (void)fio.SleepForNs(80ms);
                if (reader_done) {
                    break;
                }
                if (!fio.Send(wfd, std::span{&b, 1})) {
                    break;
                }
            }
        });

        io.RunUntilDone();
        ASSERT_FALSE(recv_res.has_value());
        EXPECT_EQ(recv_res.error().Value(), ETIMEDOUT);
    }

    // 2. SendAll cumulative timeout
    {
        int sv[2]{-1, -1};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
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
            send_res = fio.Timeout(150ms).SendAll(wfd, payload);
            writer_done = true;
        });

        (void)io.Spawn([&](IO& fio) noexcept {
            std::vector<std::byte> sink(chunk);
            while (!writer_done) {
                (void)fio.SleepForNs(40ms);
                if (writer_done) {
                    break;
                }
                (void)fio.Timeout(100ms).Recv(rfd, sink);
            }
        });

        io.RunUntilDone();
        ASSERT_FALSE(send_res.has_value());
        EXPECT_EQ(send_res.error().Value(), ETIMEDOUT);
    }
}

namespace {

template <typename T>
concept HasReadFixed = requires(T t, const UniqueFd& fd, FixedBuffer& b) { t.ReadFixed(fd, b); };
template <typename T>
concept HasWriteFixed =
    requires(T t, const UniqueFd& fd, const FixedBuffer& b) { t.WriteFixed(fd, b); };
template <typename T>
concept HasFsync = requires(T t, const UniqueFd& fd) { t.Fsync(fd); };

static_assert(!HasReadFixed<Timed>);
static_assert(!HasWriteFixed<Timed>);
static_assert(!HasFsync<Timed>);

}  // namespace

TEST(IOCorrectnessTest, TimedHandleSharedDeadlineAcrossCalls) {
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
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
        first_res = t.RecvExact(rfd, hdr);
        second_res = t.RecvExact(rfd, body);
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);
        expired_after = t.Expired();
        rem_after = t.Remaining();
    });

    (void)io.Spawn([&](IO& fio) noexcept {
        const std::array<std::byte, 4> hdr{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        (void)fio.SleepForNs(50ms);
        (void)fio.SendAll(wfd, hdr);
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
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    const std::array<std::byte, 4> payload{std::byte{'a'}, std::byte{'b'}, std::byte{'c'},
                                           std::byte{'d'}};
    ASSERT_EQ(::send(wfd.Get(), payload.data(), payload.size(), 0), 4);

    IO io{0, IoOptions{}};
    Result<uint32_t> zero_res = 0u;
    Result<uint32_t> neg_res = 0u;
    Result<uint32_t> epoch_res = 0u;
    Result<void> empty_exact_res;
    Result<uint32_t> untimed_res = 0u;
    std::array<std::byte, 4> buf{};
    std::chrono::microseconds fast_elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        const auto t0 = std::chrono::steady_clock::now();
        zero_res = fio.Timeout(0ns).Recv(rfd, buf);
        neg_res = fio.Timeout(-5ms).Recv(rfd, buf);
        epoch_res = fio.Deadline(std::chrono::steady_clock::time_point{}).Recv(rfd, buf);
        empty_exact_res = fio.Timeout(0ns).RecvExact(rfd, {});
        fast_elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0);

        // Data must still be intact in the socket because nothing was submitted.
        untimed_res = fio.Recv(rfd, buf);
    });

    io.RunUntilDone();
    ASSERT_FALSE(zero_res.has_value());
    EXPECT_EQ(zero_res.error().Value(), ETIMEDOUT);
    ASSERT_FALSE(neg_res.has_value());
    EXPECT_EQ(neg_res.error().Value(), ETIMEDOUT);
    ASSERT_FALSE(epoch_res.has_value());
    EXPECT_EQ(epoch_res.error().Value(), ETIMEDOUT);
    ASSERT_FALSE(empty_exact_res.has_value());
    EXPECT_EQ(empty_exact_res.error().Value(), ETIMEDOUT);
    EXPECT_LT(fast_elapsed.count(), 5000);

    ASSERT_TRUE(untimed_res.has_value());
    EXPECT_EQ(*untimed_res, 4u);
    EXPECT_EQ(buf, payload);
}

TEST(IOCorrectnessTest, OneMsTimerPrecision) {
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = 0u;
    std::chrono::milliseconds elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const auto t0 = std::chrono::steady_clock::now();
        recv_res = fio.Timeout(20ms).Recv(rfd, buf);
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
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> tight_res = 0u;
    Result<uint32_t> loose_res = 0u;
    std::chrono::milliseconds tight_ms{0};
    std::chrono::milliseconds loose_ms{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const auto t0 = std::chrono::steady_clock::now();
        tight_res = fio.Timeout(5s).Timeout(50ms).Recv(rfd, buf);
        const auto t1 = std::chrono::steady_clock::now();
        loose_res = fio.Timeout(100ms).Timeout(10s).Recv(rfd, buf);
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
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = 0u;
    std::chrono::milliseconds elapsed{0};

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        const auto t0 = std::chrono::steady_clock::now();
        recv_res = fio.Deadline(t0 + 30ms).Recv(rfd, buf);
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
    int sv[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv), 0);
    UniqueFd rfd{sv[0]};
    UniqueFd wfd{sv[1]};

    IO io{0, IoOptions{}};
    Result<uint32_t> recv_res = 0u;

    (void)io.Spawn([&](IO& fio) noexcept {
        std::array<std::byte, 8> buf{};
        recv_res = fio.Timeout(20ms).Recv(rfd, buf);
    });

    const auto t0 = std::chrono::steady_clock::now();
    io.RunUntilDone();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);

    ASSERT_FALSE(recv_res.has_value());
    EXPECT_EQ(recv_res.error().Value(), ETIMEDOUT);
    EXPECT_LT(elapsed.count(), 120);
}
