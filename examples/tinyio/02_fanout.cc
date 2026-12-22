//
// Fan-out TCP health-checker: probe a list of hostnames concurrently and
// report UP/DOWN with round-trip latency.
// Demonstrates Latch (fan-out/fan-in) and Semaphore throttle.
//
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <chrono>
#include <format>
#include <iostream>
#include <stop_token>
#include <string>
#include <vector>

#include "tinyio/tinyio.hpp"

#include "argparse.hpp"

using tinyio::IO;
using tinyio::Latch;
using tinyio::Result;
using tinyio::Semaphore;
using tinyio::SocketAddress;
using tinyio::UniqueFd;

namespace {
uint16_t g_port = 443;

struct Target {
    std::string host;
    SocketAddress addr;
};

std::vector<Target> targets;

Result<double> ProbeTarget(IO& io, const Target& t, Semaphore& gate) noexcept {
    gate.Acquire();
    const auto t0 = std::chrono::steady_clock::now();
    const UniqueFd sock{::socket(t.addr.addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0)};

    if (!sock.Valid()) {
        gate.Release();
        return tinyio::Error::FailErrno(errno, "socket");
    }

    const int timeout_ms = 2000;
    (void)::setsockopt(sock.Get(), IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout_ms, sizeof(timeout_ms));

    const auto r = io.Connect(sock, t.addr);
    gate.Release();
    TRY_LOG_ERR_VOID(r, "connect");

    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void RunProbes(IO& io) noexcept {
    Semaphore gate(io, 64);  // at most 64 probes in flight
    Latch done(io, static_cast<std::ptrdiff_t>(targets.size()));
    std::vector<Result<double>> results(targets.size(),
                                        tinyio::Error::FailErrno(ECANCELED, "spawn"));

    for (size_t i = 0; i < targets.size(); ++i) {
        const auto& t = targets[i];
        auto res = io.Spawn([&gate, &done, &results, &t, i](IO& fio) noexcept {
            results[i] = ProbeTarget(fio, t, gate);
            done.CountDown();
        });
        if (!res) {
            results[i] = std::unexpected(res.error());
            done.CountDown();
            TINYIO_LOG(error, "failed to spawn probe for {}: [{}] {}", t.host,
                       res.error().Context(), res.error().Message());
        }
    }

    // everyone wait here, the line completed before we move on
    done.Wait();

    for (size_t i = 0; i < targets.size(); ++i) {
        if (results[i].has_value()) {
            std::cout << std::format("{:<24} UP    {:>6.1f} ms\n", targets[i].host, *results[i]);
        } else {
            std::cout << std::format(
                "{:<24} DOWN  ({})\n", targets[i].host,
                results[i].error().Value() == ETIMEDOUT ? "timeout" : "refused");
        }
    }
}
}  // namespace

int main(const int argc, char** argv) {
    tinyio::SetLogLevel(tinyio::LogLevel::info);
    std::vector<std::string> hosts;
    argparse::ArgParser args("Probe hosts concurrently and report UP/DOWN with latency.");
    args.Option("port", g_port, "TCP port to probe").Positionals(hosts, "HOST", "hosts to probe");
    if (const auto exit_code = args.Parse(argc, argv)) {
        return *exit_code;
    }

    if (hosts.empty()) {
        TINYIO_LOG(error, "no hosts specified");
        args.PrintHelp(stderr);
        return 2;
    }

    // DNS is blocking -> resolve up front, before the event loop runs.
    for (const auto& host : hosts) {
        auto a = tinyio::ResolveIp(host, g_port);
        if (!a) {
            TINYIO_LOG(error, "{:<24} resolve failed ({})", host, a.error().Value());
            continue;
        }
        targets.push_back({.host = host, .addr = *a});
    }

    if (targets.empty()) {
        TINYIO_LOG(error, "no valid targets to probe");
        return 1;
    }

    TINYIO_LOG(info, "probing {} target(s) on port {}", targets.size(), g_port);

    IO io{0, tinyio::IoOptions{}};
    std::stop_source ss;

    if (auto res = io.Spawn([&ss](IO& fio) noexcept {
            RunProbes(fio);
            (void)ss.request_stop();
        });
        !res.has_value()) {
        TINYIO_LOG(error, "failed to spawn: [{}] {}", res.error().Context(), res.error().Message());
        return 1;
    }

    io.Run(ss.get_token());
}
