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
#include <iterator>
#include <stop_token>
#include <system_error>
#include <thread>

#include <gtest/gtest.h>

#include "tinyio/detail/sanitizer_hooks.hpp"
#include "tinyio/net/tcp_listener.hpp"
#include "tinyio/runtime/runtime.hpp"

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

        auto write_res = fio.WriteFixed(fd, fixed_buf, test_data.size(), 0);
        ASSERT_TRUE(write_res.has_value());
        EXPECT_EQ(*write_res, test_data.size());

        std::memset(fixed_buf.Ptr(), 0, test_data.size());

        auto read_res = fio.ReadFixed(fd, fixed_buf, test_data.size(), 0);
        ASSERT_TRUE(read_res.has_value());
        EXPECT_EQ(*read_res, test_data.size());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(fixed_buf.Ptr()), *read_res),
                  test_data);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(file_path);
    });
    io.RunUntilDone();
}

// A range outside the slot is an EINVAL, not a wild pointer into the next
// slot: the kernel resolves the buf_index against the registered table and
// would happily write past the end of the buffer it was given.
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

        // The buffer offset is past the end of the slot:
        // ReadFixed(fd, buf, len, file_offset, buffer_offset).
        auto read_res = fio.ReadFixed(fd, fixed_buf, 16, 0, 4096);
        ASSERT_FALSE(read_res.has_value());
        EXPECT_EQ(read_res.error().Value(), EINVAL);

        // The length is zero.
        auto write_res = fio.WriteFixed(fd, fixed_buf, 0, 0);
        ASSERT_FALSE(write_res.has_value());
        EXPECT_EQ(write_res.error().Value(), EINVAL);

        // A length that runs past the end of the slot is clamped to what is
        // left of it, so the transfer stays inside the registered buffer.
        auto clamped = fio.WriteFixed(fd, fixed_buf, 8192, 0, 4090);
        ASSERT_TRUE(clamped.has_value());
        EXPECT_EQ(*clamped, 6u);

        // 2-argument convenience overload writes/reads the full slot, and
        // 3-argument overload specifies length unambiguously.
        auto three_arg = fio.WriteFixed(fd, fixed_buf, 16);
        ASSERT_TRUE(three_arg.has_value());
        EXPECT_EQ(*three_arg, 16u);

        // Negative file_offset < -1 is rejected with EINVAL.
        auto neg_off = fio.ReadFixed(fd, fixed_buf, 16, -2);
        ASSERT_FALSE(neg_off.has_value());
        EXPECT_EQ(neg_off.error().Value(), EINVAL);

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
        read_res = fio.ReadExact(rfd, buf, -1, 150ms);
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
        write_res = fio.WriteAll(wfd, payload, -1, 150ms);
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
            (void)fio.Read(rfd, sink, -1, 100ms);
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
        read_res = fio.Read(rfd, buf, -1, std::chrono::nanoseconds::max());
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
