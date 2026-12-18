//
// Multithreaded echo client using tinyio
//
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyio/tinyio.hpp"

#include "argparse.hpp"

using tinyio::IO;
using tinyio::Result;
using tinyio::SocketAddress;
using tinyio::UniqueFd;

namespace {
struct Options {
    std::string ip = "127.0.0.1";
    uint16_t port = 8080;
    uint64_t threads = 4;
    uint64_t clients_per_thread = 10;
    uint64_t messages = 100;
};

Options g_opts;

std::atomic<uint64_t> total_success{0};
std::atomic<uint64_t> total_errors{0};

Result<void> SendAll(IO& io, const UniqueFd& fd, const void* data, size_t len) noexcept {
    const auto* ptr = static_cast<const std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = const_cast<std::byte*>(ptr), .iov_len = len};
        TRY(sent, io.Send(fd, std::span{&iov, 1}));
        if (sent == 0) {
            return tinyio::Error::FailErrno(EIO, "send_all");
        }
        ptr += sent;
        len -= sent;
    }
    return {};
}

Result<void> RecvExact(IO& io, const UniqueFd& fd, void* data, size_t len) noexcept {
    auto* ptr = static_cast<std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = ptr, .iov_len = len};
        TRY(got, io.Recv(fd, std::span{&iov, 1}));
        if (got == 0) {
            return tinyio::Error::FailErrno(EIO, "recv_exact");
        }
        ptr += got;
        len -= got;
    }
    return {};
}

Result<void> RunClient(IO& io, const uint64_t thread_id, const uint64_t client_id) {
    TRY(addr, SocketAddress::V4(g_opts.port, g_opts.ip.c_str()));
    UniqueFd sock{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    if (!sock.Valid()) {
        return tinyio::Error::FailErrno(errno, "socket");
    }

    if (auto err = io.Connect(sock, addr); !err.has_value()) {
        return err;
    }

    const std::string msg =
        "Hello from thread " + std::to_string(thread_id) + " client " + std::to_string(client_id);
    std::array<std::byte, 4096> buf;

    for (uint64_t i = 0; i < g_opts.messages; ++i) {
        TRY_LOG_ERR_VOID(SendAll(io, sock, msg.data(), msg.size()), "send to server");

        TRY_LOG_ERR_VOID(RecvExact(io, sock, buf.data(), msg.size()), "recv from server");

        const std::string_view rec_msg(reinterpret_cast<const char*>(buf.data()), msg.size());
        if (rec_msg != msg) {
            return tinyio::Error::FailErrno(EBADMSG, "corrupted message");
        }
    }

    ++total_success;
    TRY_LOG_ERR_VOID(io.Close(std::move(sock)), "close sock");
    return {};
}

void ThreadWorker(uint64_t thread_id) {
    IO io{static_cast<uint16_t>(thread_id), tinyio::IoOptions{}};

    for (uint64_t c = 0; c < g_opts.clients_per_thread; ++c) {
        std::move_only_function<void(IO&) noexcept> task = [thread_id,
                                                            c](IO& nio) mutable noexcept -> void {
            if (auto err = RunClient(nio, thread_id, c); !err.has_value()) {
                ++total_errors;
                TINYIO_LOG(error, "Client {}-{} error: [{}] {}", thread_id, c,
                           err.error().Context(), err.error().Message());
            }
        };

        if (auto res = io.Spawn(std::move(task)); !res.has_value()) {
            ++total_errors;
            TINYIO_LOG(error, "Failed to spawn client {}-{}", thread_id, c);
        }
    }

    io.RunUntilDone();
}
}  // namespace

int main(int argc, char** argv) {
    tinyio::SetLogLevel(tinyio::LogLevel::info);
    argparse::ArgParser args("Multithreaded echo client.");
    args.Option("ip", g_opts.ip, "server address")
        .Option("port", g_opts.port, "server port")
        .Option("threads", g_opts.threads, "client threads")
        .Option("clients_per_thread", g_opts.clients_per_thread, "connections per thread")
        .Option("messages", g_opts.messages, "messages per connection");
    if (auto exit_code = args.Parse(argc, argv)) {
        return *exit_code;
    }

    TINYIO_LOG(info,
               "Starting client with {} threads, {} clients per thread, {} messages per client",
               g_opts.threads, g_opts.clients_per_thread, g_opts.messages);

    std::vector<std::thread> threads;
    for (uint64_t i = 0; i < g_opts.threads; ++i) {
        threads.emplace_back(ThreadWorker, i);
    }

    for (auto& t : threads) {
        t.join();
    }

    TINYIO_LOG(info, "Total success: {}", total_success.load());
    TINYIO_LOG(info, "Total errors: {}", total_errors.load());

    return total_errors.load() == 0 ? 0 : 1;
}
