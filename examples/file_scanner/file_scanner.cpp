// Parallel literal-pattern file scanner (grep -rnF lite) over a directory tree.
//
// Showcases tinyio's async file I/O and FixedBuffer idioms across W threads x K fibers:
//   - Pre-registered FixedBuffer pool (1:1 lease per fiber, bounded memory & FDs)
//   - Cooperative single-thread sharing: K fibers on one Runtime write directly
//     into their thread-local result with zero locks
//   - Async Open / Read (short-read resume via buf_off) / Close with TINYIO_TRY
//   - Exact streaming cross-chunk matching & 1-based line numbers (zero overlap re-reads)
//   - Optional O_DIRECT (reusing BufferArena's 2 MiB alignment) & linked I/O timeouts
//   - Optional atomic report write (Open -> Write -> Ftruncate -> Fsync -> Close -> Rename)

#include <fcntl.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "tinyio/check.hpp"
#include "tinyio/fd.hpp"
#include "tinyio/fixed_buffer.hpp"
#include "tinyio/logging.hpp"
#include "tinyio/result.hpp"
#include "tinyio/runtime.hpp"

#include "argparse.hpp"

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t k_direct_align = 4096U;
constexpr std::size_t k_max_pattern_len = 4096U;

struct Config {
    std::filesystem::path dir = ".";
    std::string pattern = "TINYIO_";
    std::uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 1U, 4U);
    std::uint32_t concurrency = 16U;
    tinyio::SizeClass chunk_class = tinyio::SizeClass::K64;
    bool direct = false;
    std::uint64_t io_timeout_ms = 0U;
    std::size_t max_matches_per_file = 5U;
    std::filesystem::path out_path;
    bool verbose = false;

    [[nodiscard]] std::chrono::nanoseconds IoTimeout() const noexcept {
        return io_timeout_ms == 0U ? tinyio::k_no_timeout
                                   : std::chrono::milliseconds(io_timeout_ms);
    }

    [[nodiscard]] int OpenFlags() const noexcept { return O_RDONLY | (direct ? O_DIRECT : 0); }
};

struct FileEntry {
    std::string path;
    std::string display_name;
    std::uint64_t size = 0;
};

struct MatchSample {
    std::uint64_t line = 0;         // 1-based line number
    std::uint64_t byte_offset = 0;  // 0-based byte offset in file
};

struct FileReport {
    std::string display_name;
    std::uint64_t size = 0;
    std::uint64_t match_count = 0;
    std::vector<MatchSample> samples{};
};

struct FileError {
    std::string path;
    std::errc error{};
};

struct ThreadResult {
    std::uint64_t files_ok = 0;
    std::uint64_t chunks_read = 0;
    std::uint64_t bytes_read = 0;
    std::vector<FileReport> reports{};
    std::vector<FileError> errors{};
};

struct DiscoveryResult {
    std::vector<FileEntry> files{};
    std::uint64_t total_bytes = 0;
    double elapsed_ms = 0.0;
};

struct ScanSummary {
    std::uint64_t files_ok = 0;
    std::uint64_t chunks_read = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t total_matches = 0;
    double wall_ms = 0.0;
    std::vector<FileReport> reports{};
    std::vector<FileError> errors{};
};

[[nodiscard]] constexpr std::uint64_t AlignUp4K(std::uint64_t n) noexcept {
    return (n + k_direct_align - 1U) & ~(k_direct_align - 1U);
}

[[nodiscard]] std::optional<tinyio::SizeClass> ParseChunkClass(std::string_view text) noexcept {
    if (text == "4K" || text == "4k") {
        return tinyio::SizeClass::K4;
    }
    if (text == "16K" || text == "16k") {
        return tinyio::SizeClass::K16;
    }
    if (text == "64K" || text == "64k") {
        return tinyio::SizeClass::K64;
    }
    if (text == "256K" || text == "256k") {
        return tinyio::SizeClass::K256;
    }
    if (text == "1M" || text == "1m") {
        return tinyio::SizeClass::M1;
    }
    return std::nullopt;
}

[[nodiscard]] std::string_view ChunkLabel(tinyio::SizeClass cls) noexcept {
    switch (cls) {
        case tinyio::SizeClass::K4:
            return "4K";
        case tinyio::SizeClass::K16:
            return "16K";
        case tinyio::SizeClass::K64:
            return "64K";
        case tinyio::SizeClass::K256:
            return "256K";
        case tinyio::SizeClass::M1:
            return "1M";
    }
    std::unreachable();
}

// -----------------------------------------------------------------------------
// Streaming literal-pattern scanner with exact 1-based line numbers.
//
// Because `pattern` contains no '\n', any match straddling two chunks cannot
// contain a '\n' either. Keeping only the trailing suffix after the last '\n'
// (at most pattern.size() - 1 bytes) guarantees `tail_` has zero newlines, so
// every boundary match lies on `line_` without re-reading overlap from disk.
// -----------------------------------------------------------------------------

class LineScanner {
public:
    LineScanner(std::string_view pattern, std::size_t max_samples)
        : pattern_(pattern), max_samples_(max_samples) {}

    void Feed(std::string_view chunk, std::uint64_t file_offset) {
        const std::size_t pat_len = pattern_.size();

        // 1. Check matches starting in `tail_` and completing in `chunk`.
        if (!tail_.empty() && pat_len > 1U) {
            const std::size_t tail_len = tail_.size();
            const std::size_t prefix_len = std::min(chunk.size(), pat_len - 1U);
            bridge_.assign(tail_);
            bridge_.append(chunk.data(), prefix_len);

            std::size_t pos = 0;
            while (pos < tail_len) {
                const std::size_t hit = bridge_.find(pattern_, pos);
                if (hit == std::string::npos || hit >= tail_len) {
                    break;
                }
                RecordMatch(line_, file_offset - tail_len + hit);
                pos = hit + 1U;
            }
        }

        // 2. Scan matches starting inside `chunk`, advancing `line_` across '\n'.
        std::size_t nl_pos = 0;
        std::size_t search_pos = 0;
        while (search_pos < chunk.size()) {
            const std::size_t hit = chunk.find(pattern_, search_pos);
            if (hit == std::string_view::npos) {
                break;
            }
            line_ += CountNewlines(chunk.substr(nl_pos, hit - nl_pos));
            nl_pos = hit;
            RecordMatch(line_, file_offset + hit);
            search_pos = hit + 1U;
        }
        line_ += CountNewlines(chunk.substr(nl_pos));

        // 3. Keep at most (pat_len - 1) trailing bytes after the last '\n'.
        if (pat_len > 1U) {
            UpdateTail(chunk, pat_len - 1U);
        }
    }

    [[nodiscard]] std::uint64_t MatchCount() const noexcept { return match_count_; }
    [[nodiscard]] std::vector<MatchSample> TakeSamples() noexcept { return std::move(samples_); }

private:
    static std::uint64_t CountNewlines(std::string_view sv) noexcept {
        return static_cast<std::uint64_t>(std::ranges::count(sv, '\n'));
    }

    void RecordMatch(std::uint64_t line, std::uint64_t byte_offset) {
        ++match_count_;
        if (max_samples_ == 0U || samples_.size() < max_samples_) {
            samples_.push_back(MatchSample{.line = line, .byte_offset = byte_offset});
        }
    }

    void UpdateTail(std::string_view chunk, std::size_t max_tail) {
        if (chunk.size() >= max_tail) {
            tail_.assign(chunk.substr(chunk.size() - max_tail));
        } else {
            tail_.append(chunk);
            if (tail_.size() > max_tail) {
                tail_.erase(0, tail_.size() - max_tail);
            }
        }
        if (const std::size_t last_nl = tail_.rfind('\n'); last_nl != std::string::npos) {
            tail_.erase(0, last_nl + 1U);
        }
    }

    std::string_view pattern_;
    std::size_t max_samples_ = 0;
    std::uint64_t line_ = 1;
    std::uint64_t match_count_ = 0;
    std::string tail_;
    std::string bridge_;
    std::vector<MatchSample> samples_;
};

// -----------------------------------------------------------------------------
// Async file I/O helpers
// -----------------------------------------------------------------------------

// Reads up to `want` bytes into `buf` (handling short reads via `buf_off`).
// In O_DIRECT mode, rounds each request up to 4 KiB (safe because buf.Size() is
// a multiple of 4 KiB and `want <= buf.Size()`).
tinyio::Result<std::uint64_t> ReadChunk(tinyio::Runtime& rt, const tinyio::UniqueFd& fd,
                                        tinyio::FixedBuffer& buf, std::uint64_t file_offset,
                                        std::uint64_t want, bool direct,
                                        std::chrono::nanoseconds timeout) {
    std::uint64_t got = 0;
    while (got < want) {
        if (direct && (got & (k_direct_align - 1U)) != 0U) {
            return tinyio::Err(std::errc::io_error);
        }
        const std::uint64_t remaining = want - got;
        const std::uint64_t step = direct ? AlignUp4K(remaining) : remaining;
        const std::uint32_t n =
            TINYIO_TRY(rt.Read(fd, buf, static_cast<std::uint32_t>(step), file_offset + got,
                               static_cast<std::uint32_t>(got), timeout));
        if (n == 0U) {
            break;  // EOF or file shrank concurrently
        }
        got += n;
    }
    return std::min(got, want);
}

tinyio::Result<FileReport> ScanFile(tinyio::Runtime& rt, const Config& cfg, const FileEntry& file,
                                    tinyio::FixedBuffer& buf, ThreadResult& stats) {
    FileReport report{.display_name = file.display_name, .size = file.size};
    if (file.size == 0U) {
        return report;
    }

    auto fd = TINYIO_TRY(rt.Open(file.path.c_str(), cfg.OpenFlags(), 0, cfg.IoTimeout()));
    LineScanner scanner(cfg.pattern, cfg.max_matches_per_file);

    std::uint64_t offset = 0;
    while (offset < file.size) {
        const std::uint64_t want = std::min<std::uint64_t>(buf.Size(), file.size - offset);
        auto read_res = ReadChunk(rt, fd, buf, offset, want, cfg.direct, cfg.IoTimeout());
        if (!read_res) {
            (void)rt.Close(std::move(fd));
            return tinyio::Err(read_res.error());
        }
        const std::uint64_t n = *read_res;
        if (n == 0U) {
            break;
        }
        stats.bytes_read += n;
        ++stats.chunks_read;

        const std::string_view view(reinterpret_cast<const char*>(buf.Data()),
                                    static_cast<std::size_t>(n));
        scanner.Feed(view, offset);
        offset += n;
        if (n < want) {
            break;  // EOF reached early
        }
    }

    (void)rt.Close(std::move(fd));
    report.match_count = scanner.MatchCount();
    report.samples = scanner.TakeSamples();
    return report;
}

// -----------------------------------------------------------------------------
// Discovery, worker execution, and atomic report persistence
// -----------------------------------------------------------------------------

tinyio::Result<DiscoveryResult> DiscoverFiles(const std::filesystem::path& root) {
    const auto t0 = Clock::now();
    DiscoveryResult out;
    std::error_code ec;

    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) {
        return tinyio::Err(static_cast<std::errc>(ec.value()));
    }

    for (const std::filesystem::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        const auto& entry = *it;
        if (entry.is_symlink(ec) || ec || !entry.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        const std::uint64_t size = entry.file_size(ec);
        if (ec) {
            ec.clear();
            continue;
        }
        const auto rel = std::filesystem::relative(entry.path(), root, ec);
        out.files.push_back(FileEntry{
            .path = entry.path().string(),
            .display_name = ec ? entry.path().filename().string() : rel.string(),
            .size = size,
        });
        ec.clear();
        out.total_bytes += size;
    }

    std::ranges::sort(out.files, {}, &FileEntry::path);
    out.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return out;
}

void RunWorker(tinyio::Runtime& rt, const Config& cfg, std::span<const FileEntry> files,
               std::atomic<std::size_t>& next_file, ThreadResult& out) {
    // All `cfg.concurrency` fibers run cooperatively on this single Runtime thread,
    // so they write directly into `out` with zero locks and zero post-run merge.
    for (std::uint32_t f = 0; f < cfg.concurrency; ++f) {
        TINYIO_CHECK(rt.Spawn([&rt, &cfg, files, &next_file, &out] {
            auto buf = rt.GetBuffer(cfg.chunk_class);
            TINYIO_CHECK(buf.has_value()) << "1:1 FixedBuffer lease failed";

            for (;;) {
                const std::size_t idx = next_file.fetch_add(1U, std::memory_order_relaxed);
                if (idx >= files.size()) {
                    break;
                }
                const FileEntry& file = files[idx];
                if (auto res = ScanFile(rt, cfg, file, *buf, out)) {
                    ++out.files_ok;
                    if (res->match_count > 0U) {
                        out.reports.push_back(std::move(*res));
                    }
                } else {
                    out.errors.push_back(FileError{.path = file.path, .error = res.error()});
                }
            }
        }));
    }

    rt.Run({});
}

tinyio::Result<ScanSummary> RunScan(const Config& cfg, std::span<const FileEntry> files) {
    const std::uint32_t sq = static_cast<std::uint32_t>(
        std::bit_ceil(std::max<std::size_t>(64U, (2U * cfg.concurrency) + 16U)));
    const tinyio::RuntimeConfig rt_cfg{
        .max_fibers = cfg.concurrency,
        .ring_cfg{.sq_entries = sq, .cq_entries = 4U * sq},
        .buffer_pools = tinyio::BufferPoolConfig{}.Set(cfg.chunk_class, cfg.concurrency),
    };

    // Construct every Runtime up front on main() so ENOMEM (ulimit -l) is caught
    // cleanly here instead of calling std::terminate() inside a std::jthread.
    std::deque<tinyio::Runtime> runtimes;
    try {
        for (std::uint32_t t = 0; t < cfg.threads; ++t) {
            runtimes.emplace_back(rt_cfg);
        }
    } catch (const std::system_error& e) {
        TINYIO_LOG(error,
                   "runtime setup failed: {} (if ENOMEM, check `ulimit -l` or lower "
                   "--threads/--concurrency/--chunk-size)",
                   e.what());
        return tinyio::Err(static_cast<std::errc>(e.code().value()));
    }

    std::atomic<std::size_t> next_file{0};
    std::vector<ThreadResult> thread_results(cfg.threads);
    const auto t0 = Clock::now();
    {
        std::vector<std::jthread> workers;
        workers.reserve(cfg.threads);
        for (std::uint32_t t = 0; t < cfg.threads; ++t) {
            workers.emplace_back(
                [&rt = runtimes[t], &cfg, files, &next_file, &out = thread_results[t]] {
                    RunWorker(rt, cfg, files, next_file, out);
                });
        }
    }  // joins all workers before ~Runtime()
    const double wall_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    ScanSummary summary{.wall_ms = wall_ms};
    for (ThreadResult& tres : thread_results) {
        summary.files_ok += tres.files_ok;
        summary.chunks_read += tres.chunks_read;
        summary.bytes_read += tres.bytes_read;
        for (FileReport& r : tres.reports) {
            summary.total_matches += r.match_count;
            summary.reports.push_back(std::move(r));
        }
        summary.errors.append_range(std::move(tres.errors));
    }

    std::ranges::sort(summary.reports, [](const FileReport& a, const FileReport& b) {
        return std::tie(b.match_count, a.display_name) < std::tie(a.match_count, b.display_name);
    });
    return summary;
}

tinyio::Result<void> WriteTempFile(tinyio::Runtime& rt, const char* tmp_path,
                                   std::string_view content) {
    auto buf = rt.GetBuffer(tinyio::SizeClass::K64);
    TINYIO_CHECK(buf.has_value());

    auto fd = TINYIO_TRY(rt.Open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644));
    std::uint64_t written = 0;
    while (written < content.size()) {
        const auto chunk_len = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(buf->Size(), content.size() - written));
        std::memcpy(buf->Data(), content.data() + written, chunk_len);

        std::uint32_t buf_off = 0;
        while (buf_off < chunk_len) {
            buf_off +=
                TINYIO_TRY(rt.Write(fd, *buf, chunk_len - buf_off, written + buf_off, buf_off));
        }
        written += chunk_len;
    }

    TINYIO_TRY(rt.Ftruncate(fd, content.size()));
    TINYIO_TRY(rt.Fsync(fd));
    return rt.Close(std::move(fd));
}

tinyio::Result<void> WriteReportAtomic(const std::filesystem::path& out_path,
                                       std::string_view report) {
    tinyio::RuntimeConfig rt_cfg{
        .max_fibers = 1,
        .buffer_pools = tinyio::BufferPoolConfig{}.Set(tinyio::SizeClass::K64, 1),
    };
    tinyio::Runtime rt(rt_cfg);
    tinyio::Result<void> status{};
    const std::string tmp = out_path.string() + ".tmp";
    const std::string dst = out_path.string();

    TINYIO_CHECK(rt.Spawn([&] {
        status = WriteTempFile(rt, tmp.c_str(), report);
        if (status) {
            status = rt.Rename(tmp.c_str(), dst.c_str());
        }
        if (!status) {
            (void)rt.Remove(tmp.c_str());
        }
    }));

    rt.Run({});
    return status;
}

// -----------------------------------------------------------------------------
// CLI & report formatting
// -----------------------------------------------------------------------------

std::optional<int> ParseArgs(int argc, char* argv[], Config& cfg) {
    std::string chunk_arg = "64K";

    argparse::ArgParser args(
        "Parallel literal-pattern file scanner using tinyio FixedBuffers and async file I/O.");
    args.Option("dir", cfg.dir, "directory to scan recursively")
        .Option("pattern", cfg.pattern, "literal single-line pattern to search")
        .Option("threads", cfg.threads, "number of worker threads/runtimes")
        .Option("concurrency", cfg.concurrency, "number of fibers and FixedBuffers per thread")
        .Option("chunk-size", chunk_arg, "chunk size: 4K, 16K, 64K, 256K, or 1M")
        .Flag("direct", cfg.direct, "open files with O_DIRECT")
        .Option("io-timeout-ms", cfg.io_timeout_ms, "per-op I/O timeout in ms (0 = none)")
        .Option("max-matches-per-file", cfg.max_matches_per_file,
                "max sample hits kept per file (0 = unlimited)")
        .Option("out", cfg.out_path, "atomically write report to this path")
        .Flag("verbose", cfg.verbose, "enable debug logging");

    if (const auto exit_code = args.Parse(argc, argv)) {
        return exit_code;
    }
    if (cfg.verbose) {
        tinyio::SetLogLevel(tinyio::LogLevel::debug);
    }

    const auto cls = ParseChunkClass(chunk_arg);
    if (!cls) {
        TINYIO_LOG(error, "invalid --chunk-size '{}' (use 4K, 16K, 64K, 256K, or 1M)", chunk_arg);
        return 2;
    }
    cfg.chunk_class = *cls;

    if (cfg.threads == 0U || cfg.concurrency == 0U) {
        TINYIO_LOG(error, "--threads and --concurrency must be > 0");
        return 2;
    }
    if (cfg.pattern.empty() || cfg.pattern.size() > k_max_pattern_len ||
        cfg.pattern.find('\n') != std::string::npos) {
        TINYIO_LOG(error, "--pattern must be 1..{} bytes and contain no newline",
                   k_max_pattern_len);
        return 2;
    }
    return std::nullopt;
}

std::string FormatReport(const Config& cfg, const DiscoveryResult& disc,
                         const ScanSummary& summary) {
    const std::uint64_t chunk_bytes = tinyio::ClassBytes(cfg.chunk_class);
    const double pinned_mib =
        static_cast<double>(std::uint64_t{cfg.threads} * cfg.concurrency * chunk_bytes) /
        (1024.0 * 1024.0);
    const double total_mib = static_cast<double>(disc.total_bytes) / (1024.0 * 1024.0);
    const double mib_per_sec = summary.wall_ms > 0.0
                                   ? (static_cast<double>(summary.bytes_read) / (1024.0 * 1024.0)) /
                                         (summary.wall_ms / 1000.0)
                                   : 0.0;

    std::string out;
    out += std::format(
        "mode={}  threads={}  concurrency={}  chunk={}  pinned={:.1f} MiB  pattern=\"{}\"\n"
        "dir={} ({} files, {:.2f} MiB; discovery {:.2f} ms)\n\n"
        "files_ok={}  files_failed={}  chunks={}  bytes={}  matches={}\n"
        "wall={:.2f} ms  throughput={:.1f} MiB/s\n",
        cfg.direct ? "direct" : "buffered", cfg.threads, cfg.concurrency,
        ChunkLabel(cfg.chunk_class), pinned_mib, cfg.pattern, cfg.dir.string(), disc.files.size(),
        total_mib, disc.elapsed_ms, summary.files_ok, summary.errors.size(), summary.chunks_read,
        summary.bytes_read, summary.total_matches, summary.wall_ms, mib_per_sec);

    if (!summary.reports.empty()) {
        out += "\nTop matching files:\n";
        const std::size_t shown = std::min<std::size_t>(summary.reports.size(), 10U);
        for (std::size_t i = 0; i < shown; ++i) {
            const FileReport& r = summary.reports[i];
            std::string hits;
            for (std::size_t j = 0; j < r.samples.size(); ++j) {
                if (j > 0U) {
                    hits += ", ";
                }
                hits += std::format("L{}@{}", r.samples[j].line, r.samples[j].byte_offset);
            }
            if (r.match_count > r.samples.size()) {
                hits += ", ...";
            }
            out += std::format("  {:<32} {:>10} B  {:>4} match{}  ({})\n", r.display_name, r.size,
                               r.match_count, r.match_count == 1U ? "" : "es", hits);
        }
    }

    if (!summary.errors.empty()) {
        out += "\nErrors:\n";
        const std::size_t shown = std::min<std::size_t>(summary.errors.size(), 10U);
        for (std::size_t i = 0; i < shown; ++i) {
            out += std::format("  {}: {}\n", summary.errors[i].path,
                               tinyio::ErrorMessage(summary.errors[i].error));
        }
        if (cfg.direct) {
            out += "Hint: O_DIRECT returns EINVAL on tmpfs/unsupported filesystems.\n";
        }
    }
    return out;
}

}  // namespace

int main(int argc, char* argv[]) {
    Config cfg;
    if (const auto exit_code = ParseArgs(argc, argv, cfg)) {
        return *exit_code;
    }

    const auto disc = DiscoverFiles(cfg.dir);
    if (!disc) {
        TINYIO_LOG(error, "cannot scan '{}': {}", cfg.dir.string(),
                   tinyio::ErrorMessage(disc.error()));
        return 1;
    }

    const auto summary = RunScan(cfg, disc->files);
    if (!summary) {
        return 1;
    }

    const std::string output = FormatReport(cfg, *disc, *summary);
    std::print("{}", output);

    bool failed = !summary->errors.empty();
    if (!cfg.out_path.empty()) {
        if (auto r = WriteReportAtomic(cfg.out_path, output); !r) {
            TINYIO_LOG(error, "failed to write report '{}': {}", cfg.out_path.string(),
                       tinyio::ErrorMessage(r.error()));
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
