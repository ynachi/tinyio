//
// Fan-out TCP health-checker: probe a list of hostnames concurrently and
// report UP/DOWN with round-trip latency.
// Demonstrates TaskGroup (fan-out/fan-in) and Semaphore throttle.
//
#include <sys/socket.h>

#include <chrono>
#include <format>
#include <iostream>
#include <string>
#include <vector>

#include "tinyio/tinyio.hpp"

#include "argparse.hpp"

using tinyio::IO;
using tinyio::Result;
using tinyio::Semaphore;
using tinyio::SocketAddress;
using tinyio::TaskGroup;
using tinyio::UniqueFd;

using namespace std::chrono_literals;

namespace {
uint16_t g_port = 443;

struct Target {
    std::string host;
    SocketAddress addr;
};

std::vector<Target> targets;

Result<double> probe_target(IO& io, const Target& t, Semaphore& gate) noexcept {
    TRY_LOG_ERR_VOID(gate.Acquire(), "semaphore acquire");
    const auto t0 = std::chrono::steady_clock::now();
    const UniqueFd sock{::socket(t.addr.addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0)};

    if (!sock.Valid()) {
        gate.Release();
        return tinyio::Error::FailErrno(errno, "socket");
    }

    const auto r = io.Connect(sock, t.addr, 2s);
    gate.Release();
    TRY_LOG_ERR_VOID(r, "connect");

    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void run_probes(IO& io) noexcept {
    Semaphore gate(io, 64);  // at most 64 probes in flight
    TaskGroup<double> probes(io, targets.size());

    for (const auto& t : targets) {
        if (auto res = probes.Spawn([&gate, &t](IO& fio) noexcept -> Result<double> {
                return probe_target(fio, t, gate);
            });
            !res) {
            TINYIO_LOG(error, "failed to spawn probe for {}: [{}] {}", t.host,
                       res.error().Context(), res.error().Message());
        }
    }

    // everyone wait here, the line completed before we move on
    if (auto res = probes.Wait(); !res) {
        TINYIO_LOG(error, "probe group interrupted: [{}] {}", res.error().Context(),
                   res.error().Message());
    }

    for (size_t i = 0; i < targets.size(); ++i) {
        if (const auto& slot = probes.Results()[i]; slot && slot->has_value()) {
            std::cout << std::format("{:<24} UP    {:>6.1f} ms\n", targets[i].host, slot->value());
        } else if (slot) {
            std::cout << std::format("{:<24} DOWN  ({})\n", targets[i].host,
                                     slot->error().Value() == ETIMEDOUT ? "timeout" : "refused");
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    tinyio::SetLogLevel(tinyio::LogLevel::info);
    std::vector<std::string> hosts;
    argparse::ArgParser args("Probe hosts concurrently and report UP/DOWN with latency.");
    args.Option("port", g_port, "TCP port to probe").Positionals(hosts, "HOST", "hosts to probe");
    if (auto exit_code = args.Parse(argc, argv)) {
        return *exit_code;
    }

    if (hosts.empty()) {
        TINYIO_LOG(error, "usage: {} [--port=443] website1.com website2.com...", argv[0]);
        return 1;
    }

    // DNS is blocking -> resolve up front, before the event loop runs.
    for (const auto& host : hosts) {
        auto a = tinyio::ResolveIp(host, g_port);
        if (!a) {
            TINYIO_LOG(error, "{:<24} resolve failed ({})", host, a.error().Value());
            continue;
        }
        targets.push_back({host, *a});
    }

    if (targets.empty()) {
        TINYIO_LOG(error, "no valid targets to probe");
        return 1;
    }

    TINYIO_LOG(info, "probing {} target(s) on port {}", targets.size(), g_port);

    IO io{0, tinyio::IoOptions{}};

    if (auto res = io.Spawn(run_probes); !res.has_value()) {
        TINYIO_LOG(error, "failed to spawn: [{}] {}", res.error().Context(), res.error().Message());
        return 1;
    }

    io.RunUntilDone();
}
