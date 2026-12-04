#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <thread>
#include <vector>

#include "tinyio/tinyio.hpp"

using namespace tinyio;
using namespace std::chrono;

namespace {
volatile std::sig_atomic_t g_stop_requested = 0;
void signal_handler(int) { g_stop_requested = 1; }
}  // namespace

Result<void> DoWrite(IO& fio, FixedBufferPool& pool, const std::string& filename) {
    TRY_LOG_ERR(fd, fio.Open(filename.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644), "open");
    TRY_LOG_ERR(buf, pool.Take(), "take_fixed_buffer");
    std::memset(buf.Span().data(), 'A', buf.Span().size());

    constexpr std::int64_t total_size = 1024LL * 1024 * 1024;

    auto start = steady_clock::now();
    std::int64_t offset = 0;
    while (offset < total_size) {
        const auto remaining = static_cast<std::size_t>(total_size - offset);
        const auto chunk = std::min(buf.Span().size(), remaining);
        TRY_LOG_ERR(written, fio.Write(fd, buf.Slice(0, chunk), offset), "write");
        if (written == 0) {
            return Error::FailErrno(EIO, "write");
        }
        offset += static_cast<std::int64_t>(written);
    }
    TRY_VOID(fio.Close(std::move(fd)));

    auto end = steady_clock::now();
    std::cout << "Sequential Write (1GB): " << duration_cast<milliseconds>(end - start).count()
              << " ms\n";
    return {};
}

Result<void> DoRead(IO& fio, FixedBufferPool& pool, const std::string& filename) {
    TRY_LOG_ERR(fd, fio.Open(filename.c_str(), O_RDONLY), "open");
    TRY_LOG_ERR(buf, pool.Take(), "take_fixed_buffer");
    constexpr std::int64_t total_size = 1024LL * 1024 * 1024;
    constexpr size_t num_reads = 100000;

    std::mt19937_64 rng(42);
    std::uniform_int_distribution<off_t> dist(0, total_size - 4096);

    auto start = steady_clock::now();
    for (size_t i = 0; i < num_reads; ++i) {
        off_t offset = dist(rng);
        TRY_LOG_ERR_VOID(fio.Read(fd, buf, offset), "read");
    }
    TRY_VOID(fio.Close(std::move(fd)));

    auto end = steady_clock::now();
    std::cout << "Random Read (100k 4KB reads): "
              << duration_cast<milliseconds>(end - start).count() << " ms\n";
    return {};
}

Result<void> SendAll(IO& fio, const UniqueFd& fd, const void* data, size_t len) noexcept {
    const auto* ptr = static_cast<const std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = const_cast<std::byte*>(ptr), .iov_len = len};
        TRY(sent, fio.Send(fd, std::span{&iov, 1}));
        if (sent == 0) {
            return Error::FailErrno(EIO, "send_all");
        }
        ptr += sent;
        len -= sent;
    }
    return {};
}

Result<void> handle_client(IO& fio, UniqueFd client_fd) noexcept {
    constexpr std::string_view kResponse =
        "HTTP/1.1 200 OK\r\nContent-Length: 13\r\nConnection: keep-alive\r\n\r\nHello, World!";
    std::byte buf[4096];
    const iovec recv_iov{.iov_base = buf, .iov_len = sizeof(buf)};
    while (true) {
        TRY(r_n, fio.Recv(client_fd, std::span{&recv_iov, 1}));
        if (r_n == 0) {
            break;
        }

        if (!SendAll(fio, client_fd, kResponse.data(), kResponse.size())) {
            break;
        }
    }
    return {};
}

Result<void> server_loop(IO& fio, uint16_t port) {
    TRY_LOG_ERR(server_fd, TcpListener::BindShared(port, "0.0.0.0", 4096), "bind");
    TINYIO_LOG(info, "[Worker {}] Listening on http://0.0.0.0:{}", fio.Id(), port);

    // Accept until the runtime stops (Accept then fails with ECANCELED). Each
    // client gets its own fiber.
    while (true) {
        auto client_fd = fio.Accept(server_fd);
        if (!client_fd) {
            if (fio.Stopping()) {
                return {};
            }
            continue;
        }
        (void)fio.Spawn([fd = std::move(*client_fd)](IO& client_fio) mutable noexcept {
            (void)handle_client(client_fio, std::move(fd));
        });
    }
}

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGPIPE, SIG_IGN);

    std::string mode = "write";
    if (argc > 1) {
        mode = argv[1];
    }

    const std::string filename = "bench.dat";
    IoOptions opts{.sq_entries = 4096};

    if (mode == "write" || mode == "read") {
        FixedBufferPool pool(mode == "write" ? 64 * 1024u : 4096u, 1);
        IO worker(0, opts);
        std::vector<iovec> iovs;
        pool.AppendRegions(iovs);
        if (auto reg = worker.RegisterBuffers(iovs); !reg) {
            std::cerr << "RegisterBuffers failed: " << reg.error().Message() << '\n';
            return 1;
        }
        (void)worker.Spawn([&](IO& fio) noexcept {
            if (mode == "write") {
                (void)DoWrite(fio, pool, filename);
            } else if (mode == "read") {
                (void)DoRead(fio, pool, filename);
            }
            g_stop_requested = 1;
        });

        std::stop_source st;
        std::thread t([&] {
            while (!g_stop_requested) {
                std::this_thread::sleep_for(milliseconds(100));
            }
            st.request_stop();
        });
        worker.Run(st.get_token());
        t.join();
    } else if (mode == "server") {
        tinyio::SetLogLevel(tinyio::LogLevel::info);
        constexpr size_t num_threads = 4;
        constexpr uint16_t port = 8082;
        std::vector<std::jthread> threads;
        std::vector<std::stop_source> stop_sources;

        for (std::uint32_t i = 0; i < num_threads; ++i) {
            stop_sources.emplace_back();
            auto st = stop_sources.back().get_token();
            threads.emplace_back([i, st, opts] {
                IO worker(i, opts);
                // port is constexpr, so the inner lambda does not have to capture it.
                (void)worker.Spawn([](IO& fio) noexcept { (void)server_loop(fio, port); });
                worker.Run(st);
            });
        }

        while (g_stop_requested == 0) {
            std::this_thread::sleep_for(milliseconds(200));
        }
        for (auto& source : stop_sources) {
            source.request_stop();
        }
        threads.clear();
    }
    return 0;
}
