// tinyio random-read disk benchmark -- deliberately mirrors yalantinglibs'
// coro_file_bench (src/coro_io/benchmark/coro_file_bench.cpp) so the three
// runtimes are directly comparable.
//
// Same methodology:
//   * 4 KiB blocks, O_DIRECT, full content verification
//   * scenarios (file_count, depth) = (1,1) (1,32) (1,128) (32,32) (128,128)
//   * depth = number of concurrent fibers => queue depth
//   * block index pattern: (iteration * 977 + worker_id * 131) % blocks
//   * IOPS / mean / p50 / p99 are medians over `--repeats` runs
//   * warmup pass before each measured pass
//
// Two modes, so measuring latency does not tax the throughput number:
//   * throughput (default, --latency-every=0): no clock reads per I/O. IOPS
//     is reads / elapsed time of the whole run; latency columns print "-".
//   * latency (--latency-every=N): each fiber times one read in N. Where the
//     clock is a syscall (no vDSO, e.g. an HPET clocksource) every timed read
//     costs ~2 us of clock reads, so N=1 can halve IOPS there; N=64 keeps that
//     well under 1% of a read.
//
// The content pattern is copied byte-for-byte from coro_io's
// file_io_fixture.hpp so every runtime reads literally the same bytes.
//
// The data file is created with mkstemp() in the CURRENT WORKING DIRECTORY --
// run this from a directory on the device you want to measure (the remote's
// /tmp is tmpfs, i.e. RAM).

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <vector>

#include "tinyio/error.hpp"
#include "tinyio/net/fd.hpp"
#include "tinyio/runtime/fiber_sync.hpp"
#include "tinyio/runtime/runtime.hpp"

#include "argparse.hpp"

namespace {
using Clock = std::chrono::steady_clock;

constexpr std::size_t kBlockSize = 4096;

// ---- identical to coro_io's file_io_test::pattern -------------------------
std::uint64_t pattern(std::uint64_t block, std::size_t word) {
    return (block + 1) * 0x9e3779b97f4a7c15ULL ^ (word + 1) * 0xd1b54a32d192ed03ULL;
}

class AlignedBuffer {
public:
    explicit AlignedBuffer(std::size_t size = kBlockSize) : size_(size) {
        if (::posix_memalign(&data_, kBlockSize, size) != 0) {
            throw std::bad_alloc();
        }
        std::memset(data_, 0, size);
    }
    ~AlignedBuffer() { std::free(data_); }
    AlignedBuffer(const AlignedBuffer&) = delete;
    AlignedBuffer& operator=(const AlignedBuffer&) = delete;
    AlignedBuffer(AlignedBuffer&& other) noexcept : data_(other.data_), size_(other.size_) {
        other.data_ = nullptr;
        other.size_ = 0;
    }
    AlignedBuffer& operator=(AlignedBuffer&& other) noexcept {
        if (this != &other) {
            std::free(data_);
            data_ = other.data_;
            size_ = other.size_;
            other.data_ = nullptr;
            other.size_ = 0;
        }
        return *this;
    }
    char* data() { return static_cast<char*>(data_); }
    std::size_t size() const { return size_; }

private:
    void* data_ = nullptr;
    std::size_t size_;
};

void fill(char* buffer, std::uint64_t first_block, std::size_t size) {
    for (std::size_t offset = 0; offset < size; offset += sizeof(std::uint64_t)) {
        auto value = pattern(first_block + offset / kBlockSize,
                             (offset % kBlockSize) / sizeof(std::uint64_t));
        std::memcpy(buffer + offset, &value, sizeof(value));
    }
}

bool verify(const char* buffer, std::uint64_t first_block, std::size_t size) {
    for (std::size_t offset = 0; offset < size; offset += sizeof(std::uint64_t)) {
        std::uint64_t value;
        std::memcpy(&value, buffer + offset, sizeof(value));
        if (value != pattern(first_block + offset / kBlockSize,
                             (offset % kBlockSize) / sizeof(std::uint64_t))) {
            return false;
        }
    }
    return true;
}

// ---- data file -----------------------------------------------------------
class DataFile {
public:
    explicit DataFile(std::size_t blocks, const std::string& existing = {})
        : blocks_(blocks), external_(!existing.empty()) {
        if (external_) {
            path_ = existing;
            fd_ = ::open(path_.c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC);
            if (fd_ < 0) {
                throw std::system_error(errno, std::system_category(), "open existing O_DIRECT");
            }
            return;
        }
        char name[] = "tinyio-disk-data-XXXXXX";
        fd_ = ::mkstemp(name);
        if (fd_ < 0) {
            throw std::system_error(errno, std::system_category(), "mkstemp");
        }
        path_ = name;
        try {
            AlignedBuffer buffer(256 * kBlockSize);
            for (std::size_t block = 0; block < blocks;) {
                std::size_t count = std::min<std::size_t>(256, blocks - block);
                std::size_t length = count * kBlockSize;
                fill(buffer.data(), block, length);
                std::size_t done = 0;
                while (done < length) {
                    ssize_t result = ::write(fd_, buffer.data() + done, length - done);
                    if (result < 0 && errno == EINTR) {
                        continue;
                    }
                    if (result <= 0) {
                        throw std::system_error(result < 0 ? errno : EIO, std::system_category(),
                                                "write");
                    }
                    done += static_cast<std::size_t>(result);
                }
                block += count;
            }
            if (::fsync(fd_) < 0) {
                throw std::system_error(errno, std::system_category(), "fsync");
            }
        } catch (...) {
            ::close(fd_);
            ::unlink(path_.c_str());
            throw;
        }
    }
    ~DataFile() {
        ::close(fd_);
        if (!external_) {
            ::unlink(path_.c_str());
        }
    }
    DataFile(const DataFile&) = delete;
    DataFile& operator=(const DataFile&) = delete;
    const std::string& path() const { return path_; }
    std::size_t blocks() const { return blocks_; }

private:
    std::string path_;
    int fd_ = -1;
    std::size_t blocks_;
    bool external_ = false;
};

// ---- benchmark -----------------------------------------------------------
struct Config {
    std::size_t operations = 20000;
    std::size_t repeats = 3;
    std::size_t file_mib = 64;
    // 0 = keep tinyio's default (SINGLE_ISSUER|DEFER_TASKRUN|TASKRUN_FLAG)
    unsigned flags = 0;
    // When set, read this existing file instead of creating one. Removes the
    // "where did the file land on the NVMe" variable from the comparison.
    std::string file_path;
    // -1 = all scenarios; 0..4 selects one of the five (QD1/32/128, indep 32/128).
    int scenario = -1;
    // 0 = throughput mode, no latency. N = latency mode: time one read in N
    // per fiber.
    std::size_t latency_every = 0;
};

// Reads done by fiber `index` when `total_ops` are split across `depth` fibers.
std::size_t ops_for_fiber(std::size_t total_ops, std::size_t depth, std::size_t index) {
    return total_ops / depth + (index < total_ops % depth ? 1 : 0);
}

// Latency samples a fiber records over `count` reads: iterations 0, N, 2N, ...
std::size_t samples_for(std::size_t count, std::size_t latency_every) {
    return latency_every == 0 ? 0 : (count + latency_every - 1) / latency_every;
}

struct Worker {
    std::vector<double> latencies;
    std::size_t errors = 0;
    std::size_t short_reads = 0;
    std::size_t corrupt = 0;
    void reset() {
        latencies.clear();
        errors = short_reads = corrupt = 0;
    }
};

struct Measurement {
    double iops;
    // mean/p50/p99 are only set in latency mode.
    double mean;
    double p50;
    double p99;
    std::size_t errors;
    std::size_t short_reads;
    std::size_t corrupt;
};

void run_phase(const std::vector<tinyio::UniqueFd>& files, std::vector<Worker>& workers,
               std::size_t total_ops, std::size_t blocks, unsigned flags,
               std::size_t latency_every) {
    const std::size_t depth = workers.size();
    // Size the sample vectors up front, so no fiber reallocates mid-run.
    for (std::size_t index = 0; index < depth; ++index) {
        workers[index].latencies.reserve(
            samples_for(ops_for_fiber(total_ops, depth, index), latency_every));
    }
    // A tinyio::IO owns its ring and is single-use: one IO per phase.
    tinyio::FixedBufferPool pool(kBlockSize, static_cast<std::uint32_t>(depth));
    tinyio::IoOptions opts;
    if (flags != 0) {
        opts.additional_uring_flags = flags;
    }
    tinyio::IO io(0, opts);
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    if (auto reg = io.RegisterBuffers(iovs); !reg) {
        throw std::runtime_error("register_buffers failed: " + reg.error().Message());
    }
    std::stop_source ss;
    (void)io.Spawn([&](tinyio::IO& fio) noexcept {
        tinyio::Latch done(fio, static_cast<std::ptrdiff_t>(depth));
        for (std::size_t index = 0; index < depth; ++index) {
            const std::size_t count = ops_for_fiber(total_ops, depth, index);
            const std::size_t file_index = index % files.size();
            // NOTE: `index` MUST be captured by value. The fiber body runs long
            // after the loop iteration that created it has ended, so a by-reference
            // capture would dangle and the fiber would read/write a bogus Worker.
            Worker* const worker = &workers[index];
            auto spawned = fio.Spawn([&, worker, index, file_index, count,
                                      latency_every](tinyio::IO& io2) noexcept {
                struct CountDownGuard {
                    tinyio::Latch& latch;
                    ~CountDownGuard() noexcept { latch.CountDown(); }
                } const guard{done};

                auto buf = pool.Take();
                if (!buf.has_value()) {
                    ++worker->errors;
                    return;
                }
                for (std::size_t iteration = 0; iteration < count; ++iteration) {
                    std::size_t block = (iteration * 977 + index * 131) % blocks;
                    // Only sampled reads touch the clock: without a vDSO clock
                    // (e.g. an HPET clocksource) each Clock::now() is a syscall.
                    const bool sampled = latency_every != 0 && iteration % latency_every == 0;
                    Clock::time_point start;
                    if (sampled) {
                        start = Clock::now();
                    }
                    auto result =
                        io2.Read(files[file_index], *buf, static_cast<off_t>(block * kBlockSize));
                    if (sampled) {
                        worker->latencies.push_back(
                            std::chrono::duration<double, std::micro>(Clock::now() - start)
                                .count());
                    }
                    if (!result.has_value()) {
                        ++worker->errors;
                        return;
                    }
                    if (*result != kBlockSize) {
                        ++worker->short_reads;
                        return;
                    }
                    if (!verify(reinterpret_cast<const char*>(buf->Span().data()), block,
                                kBlockSize)) {
                        ++worker->corrupt;
                    }
                }
            });
            if (!spawned) {
                ++worker->errors;
                done.CountDown();
            }
        }
        done.Wait();
        (void)ss.request_stop();
    });
    io.Run(ss.get_token());
}

Measurement measure(const Config& config, const DataFile& data, std::size_t file_count,
                    std::size_t depth) {
    std::vector<tinyio::UniqueFd> files;
    files.reserve(file_count);
    for (std::size_t index = 0; index < file_count; ++index) {
        int fd = ::open(data.path().c_str(), O_RDONLY | O_DIRECT | O_CLOEXEC);
        if (fd < 0) {
            throw std::system_error(errno, std::system_category(), "open O_DIRECT");
        }
        files.emplace_back(fd);
    }

    std::vector<Worker> workers;
    workers.reserve(depth);
    for (std::size_t index = 0; index < depth; ++index) {
        workers.emplace_back();
    }

    tinyio::IoOptions opts;
    (void)opts;

    // warmup
    run_phase(files, workers, depth * 8, data.blocks(), config.flags, config.latency_every);
    for (auto& worker : workers) {
        if (worker.errors || worker.short_reads || worker.corrupt) {
            throw std::runtime_error("warmup verification failed");
        }
        worker.reset();
    }

    // measured
    struct rusage ru0{};
    getrusage(RUSAGE_SELF, &ru0);
    auto start = Clock::now();
    run_phase(files, workers, config.operations, data.blocks(), config.flags, config.latency_every);
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    struct rusage ru1{};
    getrusage(RUSAGE_SELF, &ru1);
    std::printf("RUSAGE qd=%zu user=%.3f sys=%.3f vctx=%ld ivctx=%ld\n", depth,
                static_cast<double>(ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) +
                    1e-6 * static_cast<double>(ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec),
                static_cast<double>(ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                    1e-6 * static_cast<double>(ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec),
                (long)(ru1.ru_nvcsw - ru0.ru_nvcsw), (long)(ru1.ru_nivcsw - ru0.ru_nivcsw));
    std::fflush(stdout);

    Measurement measurement{};
    measurement.iops = static_cast<double>(config.operations) / seconds;
    std::size_t expected_samples = 0;
    for (std::size_t index = 0; index < depth; ++index) {
        expected_samples +=
            samples_for(ops_for_fiber(config.operations, depth, index), config.latency_every);
    }
    std::vector<double> latencies;
    latencies.reserve(expected_samples);
    for (const auto& worker : workers) {
        latencies.insert(latencies.end(), worker.latencies.begin(), worker.latencies.end());
        measurement.errors += worker.errors;
        measurement.short_reads += worker.short_reads;
        measurement.corrupt += worker.corrupt;
    }
    if (latencies.size() != expected_samples) {
        throw std::runtime_error(
            "incorrect measurement count: " + std::to_string(latencies.size()) + ", expected " +
            std::to_string(expected_samples));
    }
    if (latencies.empty()) {
        return measurement;  // throughput mode
    }
    std::sort(latencies.begin(), latencies.end());
    measurement.mean = std::accumulate(latencies.begin(), latencies.end(), 0.0) /
                       static_cast<double>(latencies.size());
    measurement.p50 = latencies[(latencies.size() - 1) / 2];
    measurement.p99 =
        latencies[static_cast<std::size_t>(0.99 * static_cast<double>(latencies.size() - 1))];
    return measurement;
}

double median(const std::vector<Measurement>& samples, double Measurement::* field) {
    std::vector<double> values;
    for (const auto& sample : samples) {
        values.push_back(sample.*field);
    }
    std::sort(values.begin(), values.end());
    return (values[(values.size() - 1) / 2] + values[values.size() / 2]) / 2;
}

bool print_summary(const char* scenario, const char* backend, std::size_t depth,
                   const std::vector<Measurement>& samples, bool latency_mode) {
    std::size_t errors = 0, short_reads = 0, corrupt = 0;
    for (const auto& sample : samples) {
        errors += sample.errors;
        short_reads += sample.short_reads;
        corrupt += sample.corrupt;
    }
    std::printf("%-12s %-12s %4zu %12.0f ", scenario, backend, depth,
                median(samples, &Measurement::iops));
    if (latency_mode) {
        std::printf("%12.2f %12.2f %12.2f ", median(samples, &Measurement::mean),
                    median(samples, &Measurement::p50), median(samples, &Measurement::p99));
    } else {
        std::printf("%12s %12s %12s ", "-", "-", "-");
    }
    std::printf("%8zu %8zu %8zu\n", errors, short_reads, corrupt);
    std::fflush(stdout);
    return errors == 0 && short_reads == 0 && corrupt == 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Config config;
        argparse::ArgParser args(
            "Mirrors coro_io's coro_file_bench: 4 KiB O_DIRECT, QD 1/32/128.\n"
            "The data file is created in the current working directory.");
        args.Option("operations", config.operations, "reads per run (128..2000000)")
            .Option("repeats", config.repeats, "runs per scenario (1..20)")
            .Option("file-mib", config.file_mib, "data file size in MiB (1..1024)")
            .Option("uring-flags", config.flags, "io_uring setup flags, 0 = tinyio's default")
            .Option("file", config.file_path, "read this existing file instead of creating one")
            .Option("scenario", config.scenario, "run only scenario 0..4, -1 = all")
            .Option("latency-every", config.latency_every,
                    "latency mode: time one read in N per fiber; 0 = throughput only");
        if (auto exit_code = args.Parse(argc, argv)) {
            return *exit_code;
        }
        if (config.operations < 128 || config.operations > 2000000 || !config.repeats ||
            config.repeats > 20 || !config.file_mib || config.file_mib > 1024) {
            throw std::invalid_argument(
                "operations: 128..2000000, repeats: 1..20, file-mib: 1..1024");
        }

        DataFile data(config.file_mib * 1024 * 1024 / kBlockSize, config.file_path);
        std::printf(
            "tinyio disk bench, operations/run=%zu, repeats=%zu, file=%zu MiB, cwd=%s, "
            "uring_flags=%u, latency_every=%zu (%s)\n",
            config.operations, config.repeats, config.file_mib,
            std::filesystem::current_path().c_str(),
            config.flags != 0 ? config.flags : tinyio::k_uring_default_additional_flag,
            config.latency_every, config.latency_every == 0 ? "throughput" : "latency");
        std::puts("IOPS/latency: per-run medians; errors/short/corrupt: totals across runs.");
        std::printf("%-12s %-12s %4s %12s %12s %12s %12s %8s %8s %8s\n", "Scenario", "Backend",
                    "QD", "IOPS", "Mean(us)", "P50(us)", "P99(us)", "Errors", "Short", "Corrupt");

        bool passed = true;
        std::size_t scenario_index = 0;
        for (auto [file_count, depth] : std::array<std::pair<std::size_t, std::size_t>, 5>{
                 {{1, 1}, {1, 32}, {1, 128}, {32, 32}, {128, 128}}}) {
            if (config.scenario >= 0 && static_cast<int>(scenario_index) != config.scenario) {
                ++scenario_index;
                continue;
            }
            ++scenario_index;
            std::vector<Measurement> samples;
            for (std::size_t repeat = 0; repeat < config.repeats; ++repeat) {
                samples.push_back(measure(config, data, file_count, depth));
            }
            const char* scenario = file_count == 1 ? "shared" : "independent";
            char backend[24];
            if (config.flags != 0) {
                std::snprintf(backend, sizeof(backend), "tinyio-f%u", config.flags);
            } else {
                std::snprintf(backend, sizeof(backend), "tinyio");
            }
            passed &= print_summary(scenario, backend, depth, samples, config.latency_every != 0);
        }
        return passed ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
