#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

#include "tinyio/error.hpp"
#include "tinyio/net/fd.hpp"
#include "tinyio/runtime/fiber_sync.hpp"
#include "tinyio/runtime/runtime.hpp"

#include "argparse.hpp"

namespace {
using Clock = std::chrono::steady_clock;

struct Options {
    std::filesystem::path path = "/tmp/tinyio-disk-bench.dat";
    std::uint64_t bytes = 1024ull * 1024ull * 1024ull;
    std::size_t block = 64ull * 1024ull;
};

// Fills `opts`. Returns the exit code when the program must stop right away
// (--help, or a usage error already reported on stderr).
std::optional<int> parse_args(int argc, char** argv, Options& opts) {
    argparse::ArgParser args("Sequential O_DIRECT write benchmark. Sizes accept k/M/G suffixes.");
    args.Option("path", opts.path, "file to write")
        .Option("bytes", opts.bytes, "total bytes to write", argparse::ParseByteSize<std::uint64_t>)
        .Option("block", opts.block, "bytes per write", argparse::ParseByteSize<std::size_t>);
    if (auto exit_code = args.Parse(argc, argv)) {
        return exit_code;
    }
    if (opts.block == 0 || opts.bytes == 0) {
        throw std::invalid_argument("bytes and block must be positive");
    }
    return std::nullopt;
}

void prepare_file(const std::filesystem::path& path, std::uint64_t bytes) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) {
        throw std::runtime_error("open failed: " + std::string(std::strerror(errno)));
    }

    const int fallocate_res = ::posix_fallocate(fd, 0, static_cast<off_t>(bytes));
    if (fallocate_res != 0) {
        ::close(fd);
        throw std::runtime_error("posix_fallocate failed: " +
                                 std::string(std::strerror(fallocate_res)));
    }

    if (::close(fd) != 0) {
        throw std::runtime_error("close failed: " + std::string(std::strerror(errno)));
    }
}

struct BenchResult {
    std::string name;
    double seconds{};
    double mib_per_sec{};
};

void print_result(const BenchResult& r) {
    std::cout << "  " << r.name;
    for (std::size_t i = r.name.size(); i < 20; ++i) {
        std::cout << ' ';
    }
    std::cout << r.seconds << "s  " << r.mib_per_sec << " MiB/s\n";
}

tinyio::Result<void> tinyio_fiber_write_all(tinyio::IO& fio, tinyio::UniqueFd& fd,
                                            const tinyio::FixedBuffer& block, std::uint64_t bytes) {
    std::uint64_t offset = 0;
    while (offset < bytes) {
        const auto len = std::min<std::uint64_t>(block.Span().size(), bytes - offset);
        TRY(written, fio.Write(fd, block.Slice(0, static_cast<std::size_t>(len)),
                               static_cast<off_t>(offset)));
        if (written != len) {
            return tinyio::Error::FailErrno(EIO, "write");
        }
        offset += len;
    }
    return {};
}

BenchResult bench_tinyio_fiber(const Options& opts) {
    const auto path = opts.path.string() + ".tinyio";
    prepare_file(path, opts.bytes);

    const int raw_fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_DIRECT);
    if (raw_fd < 0) {
        throw std::runtime_error("open tinyio file failed: " + std::string(std::strerror(errno)));
    }

    tinyio::UniqueFd fd{raw_fd};
    tinyio::FixedBufferPool pool(opts.block, 1);
    tinyio::IO io(0, tinyio::IoOptions{});
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    if (auto reg = io.RegisterBuffers(iovs); !reg) {
        throw std::runtime_error("register_buffers failed: " + reg.error().Message());
    }

    auto buf = pool.Take();
    if (!buf) {
        throw std::runtime_error("take_fixed_buffer failed: " + buf.error().Message());
    }
    std::memset(buf->Span().data(), 0x42, buf->Span().size());
    const tinyio::FixedBuffer& block = *buf;

    std::optional<tinyio::Result<void>> result;
    std::stop_source ss;

    const auto start = Clock::now();
    (void)io.Spawn([&](tinyio::IO& fio) noexcept {
        result = tinyio_fiber_write_all(fio, fd, block, opts.bytes);
        (void)ss.request_stop();
    });

    io.Run(ss.get_token());
    const auto end = Clock::now();

    if (!result.value()) {
        throw std::runtime_error("tinyio write failed: " + result.value().error().Message());
    }

    const double seconds = std::chrono::duration<double>(end - start).count();
    return {"fibers=1", seconds, static_cast<double>(opts.bytes) / (1024.0 * 1024.0) / seconds};
}

// N fibers each write a non-overlapping segment of the file concurrently.
// All fibers are on the same thread/io_uring instance, so their SQEs batch
// together in a single io_uring_submit call per tick — this is the true QD>1
// test for io_uring batching efficiency.
BenchResult bench_tinyio_concurrent(const Options& opts, std::size_t n_fibers) {
    // Align segment size down to a multiple of block (required for O_DIRECT).
    const std::uint64_t segment = (opts.bytes / n_fibers / opts.block) * opts.block;
    if (segment == 0) {
        throw std::invalid_argument(
            "too many fibers: segment size rounded to zero, reduce --fibers or increase "
            "--bytes/--block");
    }
    const std::uint64_t total = segment * n_fibers;

    const auto path = opts.path.string() + ".concurrent";
    prepare_file(path, total);

    const int raw_fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_DIRECT);
    if (raw_fd < 0) {
        throw std::runtime_error("open concurrent file failed: " +
                                 std::string(std::strerror(errno)));
    }

    tinyio::UniqueFd fd{raw_fd};
    tinyio::FixedBufferPool pool(opts.block, 1);
    tinyio::IO io(0, tinyio::IoOptions{});
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    if (auto reg = io.RegisterBuffers(iovs); !reg) {
        throw std::runtime_error("register_buffers failed: " + reg.error().Message());
    }

    auto buf = pool.Take();
    if (!buf) {
        throw std::runtime_error("take_fixed_buffer failed: " + buf.error().Message());
    }
    std::memset(buf->Span().data(), 0x42, buf->Span().size());
    const tinyio::FixedBuffer& block = *buf;

    std::stop_source ss;
    const auto start = Clock::now();

    (void)io.Spawn([&](tinyio::IO& fio) noexcept {
        tinyio::Latch done(fio, static_cast<std::ptrdiff_t>(n_fibers));

        for (std::size_t i = 0; i < n_fibers; ++i) {
            const std::uint64_t seg_start = i * segment;
            const std::uint64_t seg_end = seg_start + segment;

            // Each fiber writes its own region; all use the same read-only
            // registered slot (safe: single thread, buffer is never modified).
            auto spawned =
                fio.Spawn([&fio, &fd, &block, &done, seg_start, seg_end](tinyio::IO&) noexcept {
                    std::uint64_t offset = seg_start;
                    while (offset < seg_end) {
                        const auto len =
                            std::min<std::uint64_t>(block.Span().size(), seg_end - offset);
                        auto written = fio.Write(fd, block.Slice(0, static_cast<std::size_t>(len)),
                                                 static_cast<off_t>(offset));
                        if (!written || *written != len) {
                            break;
                        }
                        offset += len;
                    }
                    done.CountDown();
                });
            if (!spawned) {
                done.CountDown();
            }
        }

        done.Wait();
        (void)ss.request_stop();
    });

    io.Run(ss.get_token());
    const auto end = Clock::now();

    const double seconds = std::chrono::duration<double>(end - start).count();
    const std::string name = "fibers=" + std::to_string(n_fibers);
    return {name, seconds, static_cast<double>(total) / (1024.0 * 1024.0) / seconds};
}
}  // namespace

int main(int argc, char** argv) {
    try {
        Options opts;
        if (auto exit_code = parse_args(argc, argv, opts)) {
            return *exit_code;
        }

        std::cout << "Benchmarking disk write (O_DIRECT, sequential per fiber):\n"
                  << "  Total bytes : " << opts.bytes << '\n'
                  << "  Block size  : " << opts.block << '\n'
                  << "  Path        : " << opts.path << '\n'
                  << '\n';

        print_result(bench_tinyio_fiber(opts));

        for (const std::size_t n : {2, 4, 8, 16, 32}) {
            print_result(bench_tinyio_concurrent(opts, n));
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
