# tinyio

I think high perf software can be simple to understand. I built tinyio for my personal projects after
trying out various IO libs. I was frustrated to see them as black boxes, where it was pretty hard to really
understand the lifecycle of an io request.

Tinyio is a low-latency, thread-per-core async I/O runtime for Linux. Built on `io_uring` with stackful fibers.
It is powerful (it outperformed libs like alibaba photonos lib on disk and network IO), yet easy to know exactly what happens
to your io requests.

---

## What it is

tinyio gives each OS thread its own `Runtime` event loop. Work runs inside **stackful fibers** — ordinary functions that
call blocking-looking I/O operations and suspend cooperatively while the kernel processes them. There are no coroutines,
no `co_await`, no state machines.

```
OS thread
└── Runtime (event loop)
    ├── fiber: accept loop
    ├── fiber: handle client A
    └── fiber: handle client B
```

Each `Runtime` instance is **single-threaded** — only the thread that starts it in `Run()` may drive it or submit I/O.
Scaling is done horizontally by running one `Runtime` per thread; for network traffic, multiple listeners can share one
port via `SO_REUSEPORT` (`TcpListen(addr, backlog, /*reuse_port=*/true)`). Cross-thread work submission goes through
each `Runtime`'s lock-free MPSC inbox (`Post` + `Promise<T>`, with coalesced `eventfd` wakeups when idle), while
`std::stop_token` is used to signal shutdown.

---

## Requirements

| Item         | Minimum               | Notes                                                 |
|--------------|-----------------------|-------------------------------------------------------|
| Linux kernel | 6.18                  | Hard floor (no fallback for older kernels)            |
| Architecture | `x86_64` or `aarch64` | Linux only                                            |
| liburing     | 2.9                   | Pinned 2.9 fetched by default (`>= 2.9` from system)  |
| CMake        | 3.28                  | Ninja presets available in `CMakePresets.json`        |
| C++ standard | C++23                 | —                                                     |

By default, CMake downloads and builds liburing 2.9. Pass `-DTINYIO_FETCH_LIBURING=OFF` to use a system liburing
(`>= 2.9`) via pkg-config instead. Kernel 6.18+ is required for the `io_uring` and fiber stack guard-page features the
runtime relies on.

---

## Quick start

### Single-threaded file I/O

File reads and writes use pre-registered `FixedBuffer` slots configured via `RuntimeConfig::buffer_pools`.

```cpp
#include <fcntl.h>

#include <cstring>
#include <string_view>

#include "tinyio/tinyio.hpp"
using namespace tinyio;

static Result<void> hello_fiber(Runtime& rt) noexcept {
    auto fd = TINYIO_TRY(rt.Open("/tmp/hello.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644));

    auto buf = rt.GetBuffer(SizeClass::K4);
    if (!buf) {
        return Err(std::errc::resource_unavailable_try_again);
    }

    constexpr std::string_view msg = "hello from a fiber\n";
    std::memcpy(buf->Data(), msg.data(), msg.size());
    TINYIO_TRY(rt.Write(fd, *buf, static_cast<unsigned>(msg.size()), 0));

    return rt.Close(std::move(fd));
}

int main() {
    RuntimeConfig cfg;
    cfg.max_fibers = 4;
    cfg.buffer_pools.Set(SizeClass::K4, 4);
    Runtime rt(cfg);

    (void)rt.Spawn([&rt] {
        if (auto res = hello_fiber(rt); !res) {
            TINYIO_LOG(error, "hello failed: {}", ErrorMessage(res.error()));
        }
    });

    rt.Run({});
}
```

A minimal standalone example is in [examples/01_hello.cpp](examples/01_hello.cpp).

### Multi-threaded HTTP server

Each thread owns one `Runtime` instance (stored in `std::deque` because `Runtime` is non-movable). Each worker binds
the same port with `TcpListen(addr, 4096, /*reuse_port=*/true)` and runs a stopper fiber that calls `WaitForStop()`
followed by `Cancel(listener)` so parked `Accept()` calls stop taking new connections while active requests finish
(optionally falling back to `CancelAll()` after a grace sleep to evict idle keep-alive peers).

```cpp
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyio/tinyio.hpp"

constexpr std::string_view k_response =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 16\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
    "Hello, io_uring!";

static void handle_client(tinyio::Runtime& rt, std::stop_token st, tinyio::UniqueFd fd) {
    const auto response = std::as_bytes(std::span{k_response});
    std::array<std::byte, 4096> buf;

    while (!st.stop_requested()) {
        auto recv = rt.Recv(fd, buf);
        if (!recv || *recv == 0) {
            break;  // peer closed, canceled, or error
        }
        auto sent = rt.Send(fd, response);
        if (!sent) {
            break;
        }
    }
    (void)rt.Close(std::move(fd));
}

static void accept_loop(tinyio::Runtime& rt, std::stop_token st, const tinyio::UniqueFd& listener) {
    while (!st.stop_requested()) {
        auto client = rt.Accept(listener);
        if (!client) {
            if (client.error() == std::errc::operation_canceled) {
                break;
            }
            continue;
        }
        if (st.stop_requested()) {
            break;
        }
        (void)rt.Spawn([&rt, st, fd = std::move(*client)]() mutable {
            handle_client(rt, st, std::move(fd));
        });
    }
}

int main() {
    constexpr std::uint16_t num_threads = 4;
    const auto addr = tinyio::SocketAddress::Parse(8080, "0.0.0.0");
    if (!addr) {
        return 1;
    }

    // Create one Runtime and listener per worker thread; each binds to its thread in Run().
    std::deque<tinyio::Runtime> runtimes;
    std::vector<tinyio::UniqueFd> listeners;
    listeners.reserve(num_threads);
    for (std::uint16_t i = 0; i < num_threads; ++i) {
        auto listener = tinyio::TcpListen(*addr, 4096, /*reuse_port=*/true);
        if (!listener) {
            return 1;
        }
        listeners.push_back(std::move(*listener));
        runtimes.emplace_back();
    }

    std::stop_source stop;
    std::vector<std::jthread> workers;
    workers.reserve(num_threads);

    for (std::uint16_t i = 0; i < num_threads; ++i) {
        tinyio::Runtime& rt = runtimes[i];
        tinyio::UniqueFd& listener = listeners[i];
        std::stop_token st = stop.get_token();

        TINYIO_CHECK(rt.Spawn([&rt, &listener] {
            if (rt.WaitForStop()) {
                (void)rt.Cancel(listener);
            }
        }));
        TINYIO_CHECK(rt.Spawn([&rt, st, &listener] { accept_loop(rt, st, listener); }));
        workers.emplace_back([&rt, st] { rt.Run(st); });
    }

    // ... wait for SIGINT/SIGTERM via sigwait(), then stop.request_stop()
    stop.request_stop();
}
```

The full example (with `sigwait()` shutdown and CLI flags) is in
[examples/echo/echo_server.cpp](examples/echo/echo_server.cpp).

---

## API

Include `"tinyio/tinyio.hpp"` as the umbrella header, or include individual headers under `"tinyio/..."`.

### `Runtime` — the event loop

```cpp
// Construct on any thread (e.g. main); the Runtime binds to the thread that calls Run().
Runtime rt(RuntimeConfig{});

// Schedule a fiber to run inside Run(). Returns false if max_fibers are already live.
[[nodiscard]] bool rt.Spawn(std::move_only_function<void()> fn) noexcept;

// Run until no fiber is alive and `st` can no longer request a stop (empty token,
// stop requested, or all stop_sources destroyed). If Run() is already parked idle
// with no live fibers, call request_stop() before destroying the last stop_source.
void rt.Run(std::stop_token st);

// Fiber only. Lets other ready fibers run first.
void rt.Yield() noexcept;

// Fiber only. Suspends until Run()'s stop_token is requested (returns false
// immediately for an empty stop_token; returns true if stop was requested).
[[nodiscard]] bool rt.WaitForStop() noexcept;

// Fiber only. Cancels all currently in-flight ops on `fd` on this Runtime (they
// complete with std::errc::operation_canceled). Returns the count of canceled requests.
[[nodiscard]] Result<unsigned> rt.Cancel(const UniqueFd& fd) noexcept;

// Fiber only. Cancels all currently in-flight ops on this Runtime (they complete
// with std::errc::operation_canceled). Returns the count of canceled requests.
[[nodiscard]] Result<unsigned> rt.CancelAll() noexcept;

// Thread-safe. Enqueues `fn` to run on this Runtime's scheduler loop (no active
// fiber). Returns false if allocation fails.
[[nodiscard]] bool rt.Post(std::move_only_function<void()> fn) noexcept;

// Non-blocking O(1) LIFO pop from a configured fixed-buffer size class; returns
// std::nullopt when empty or unconfigured. Owner-thread only (or before Run()).
[[nodiscard]] std::optional<FixedBuffer> rt.GetBuffer(SizeClass cls) noexcept;
```

`Runtime` is not copyable and not movable. All fibers must finish, all in-flight I/O and remote calls must complete,
all queued inbox tasks must drain, and all `FixedBuffer` leases must be released before `~Runtime()`.

### I/O operations

All I/O methods must be called from inside a running fiber on the owner thread. Every call except `Close`, `Cancel`,
`CancelAll`, and `Sleep` takes an optional `timeout` (default `k_no_timeout`, i.e., `std::chrono::nanoseconds::max()`). When a
timeout expires, the call fails with `std::errc::timed_out`; zero or negative timeouts mean "only if it can complete
right away".

```cpp
// Files (Read/Write use registered FixedBuffer slots: buf_off + len <= buf.Size())
Result<UniqueFd>    rt.Open(const char* path, int flags, mode_t mode = 0,
                            std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<void>        rt.Close(UniqueFd fd) noexcept;
Result<unsigned>    rt.Read(const UniqueFd& fd, FixedBuffer& buf, unsigned len,
                            std::uint64_t offset, unsigned buf_off = 0,
                            std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<unsigned>    rt.Write(const UniqueFd& fd, const FixedBuffer& buf, unsigned len,
                             std::uint64_t offset, unsigned buf_off = 0,
                             std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<void>        rt.Fsync(const UniqueFd& fd, bool datasync = false,
                             std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<void>        rt.Ftruncate(const UniqueFd& fd, std::uint64_t length,  // kernel 6.9+
                                 std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<void>        rt.Remove(const char* path,
                              std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<void>        rt.Rename(const char* old_path, const char* new_path, unsigned flags = 0,
                              std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

// Network (Send/Recv use caller-owned spans; Send always adds MSG_NOSIGNAL)
Result<UniqueFd>    rt.Accept(const UniqueFd& listener, SocketAddress* peer = nullptr,
                              std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<UniqueFd>    rt.Connect(const SocketAddress& addr,
                               std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<std::size_t> rt.Send(const UniqueFd& fd, std::span<const std::byte> buf, int flags = 0,
                            std::chrono::nanoseconds timeout = k_no_timeout) noexcept;
Result<std::size_t> rt.Recv(const UniqueFd& fd, std::span<std::byte> buf, int flags = 0,
                            std::chrono::nanoseconds timeout = k_no_timeout) noexcept;

// Sleep (duration <= 0 yields instead of sleeping)
Result<void>        rt.Sleep(std::chrono::nanoseconds duration) noexcept;
```

Stopping a `std::stop_token` does not automatically cancel in-flight I/O or reject new submissions. Call `Cancel(fd)`
(e.g. on a listener socket to stop accepting while active requests finish) or `CancelAll()` (typically from a fiber
waiting on `WaitForStop()`) if you want parked operations to abort with `std::errc::operation_canceled`.

### `SocketAddress` and `TcpListen`

`"tinyio/net.hpp"` provides a 32-byte IPv4/IPv6 `SocketAddress` and a synchronous `TcpListen()` helper. Passing
`nullptr` (or `""`) binds the wildcard address (`0.0.0.0` / `::`); invalid IP literals fail with
`std::errc::invalid_argument`.

```cpp
Result<SocketAddress> SocketAddress::V4(std::uint16_t port, const char* ip = nullptr) noexcept;
Result<SocketAddress> SocketAddress::V6(std::uint16_t port, const char* ip = nullptr) noexcept;
Result<SocketAddress> SocketAddress::Parse(std::uint16_t port, const char* ip = nullptr) noexcept;

Result<UniqueFd> TcpListen(const SocketAddress& addr, int backlog = 4096,
                           bool reuse_port = false) noexcept;
```

`TcpListen` sets `SOCK_CLOEXEC`, `SO_REUSEADDR`, `TCP_NODELAY`, and (when `reuse_port` is `true`) `SO_REUSEPORT`. It
does **not** set `O_NONBLOCK`: `io_uring` runs socket operations asynchronously without it, and `O_NONBLOCK` would cause
fixed-buffer reads/writes on sockets to return `EAGAIN` immediately instead of waiting.

### `RuntimeConfig` and `RingConfig`

```cpp
RuntimeConfig cfg;
cfg.max_fibers            = 10'000;     // max concurrent live fibers
cfg.stack_size            = 64 * 1024;  // usable stack bytes per fiber (rounded up to page size; guard is added)
cfg.ring_cfg.sq_entries   = 1024;       // SQ ring entries
cfg.ring_cfg.cq_entries   = 16384;      // CQ ring entries
cfg.buffer_pools          = {};         // per-SizeClass fixed buffer slot counts
```

### Errors, checks, and logging

- `"tinyio/result.hpp"`: `Result<T>` is `std::expected<T, std::errc>`, with helpers `Err(std::errc)`, `Errno(int)`
  (for positive POSIX errnos), `ErrorMessage(std::errc)`, and `TINYIO_TRY(expr)` (GNU statement-expression macro
  that unwraps `Result<T>` or propagates the error early for both value-returning and `Result<void>` expressions).
- `"tinyio/logging.hpp"`: `TINYIO_LOG(level, fmt, ...)` (`debug`, `info`, `warn`, `error`; default level
  `LogLevel::warn`), `TINYIO_FATAL(fmt, ...)`, `SetLogLevel()`, `GetLogLevel()`, and `SetLogHandler()` (uses
  `std::format`).
- `"tinyio/check.hpp"`: `TINYIO_CHECK(cond) << ...` is an always-on invariant check that prints a stack trace and
  aborts on failure.

```cpp
auto listener = TcpListen(*SocketAddress::V4(8080));
if (!listener) {
    TINYIO_LOG(error, "listen failed: {}", ErrorMessage(listener.error()));
    return Err(listener.error());
}
```

### Fixed buffers

Fixed buffers provide five power-of-two size classes (`SizeClass`: `K4`, `K16`, `K64`, `K256`, `M1`) configured on
`RuntimeConfig::buffer_pools` and registered with the kernel when `Runtime` is constructed.

```cpp
RuntimeConfig cfg;
cfg.buffer_pools.Set(SizeClass::K4, 512).Set(SizeClass::K64, 64);
Runtime rt(cfg);

// Inside a fiber on rt's owner thread:
if (auto buf = rt.GetBuffer(SizeClass::K4)) {
    auto n = rt.Read(fd, *buf, buf->Size(), 0);
    if (n) {
        (void)rt.Write(fd, *buf, *n, 0);
    }
}  // ~FixedBuffer() returns the slot to rt
```

- Helpers: `SizeClassFor(std::size_t bytes)` (smallest fitting class, or `std::nullopt` for `0` or `> 1 MiB`) and
  `ClassBytes(SizeClass)`.
- `FixedBuffer` is move-only with `Empty()`, `Data()`, `Size()`, `Class()`, and `Bytes()`.
- Registered buffers are pinned memory and count against `RLIMIT_MEMLOCK` (`ulimit -l`) without `CAP_IPC_LOCK`;
  exceeding it throws `std::system_error` (`ENOMEM`).
- `FixedBuffer` leases must not outlive their `Runtime`.

### Fiber event (`Event`)

`"tinyio/event.hpp"` provides `Event`, a single-runtime broadcast event for coordinating fibers without blocking the OS
thread:

- `Event(Runtime& rt)` — bound to one `Runtime`.
- `Wait()` — fiber only; returns immediately if already set, otherwise suspends until `Set()` is called.
- `Set()` — owner-thread only (allowed outside a fiber, idempotent); wakes all waiters in FIFO order (they are queued,
  not resumed immediately).
- `IsSet()` — returns whether `Set()` has been called.
- Must have no waiting fibers when destroyed.

```cpp
tinyio::Event done(rt);
int result = 0;

(void)rt.Spawn([&] {
    rt.Yield();
    result = 42;
    done.Set();
});
done.Wait();  // suspends this fiber until Set() runs
```

### Cross-thread promise (`Promise<T>`)

`"tinyio/promise.hpp"` provides `Promise<T>` (and `Promise<void>`), a single-shot, single-waiter promise for awaiting
results from another `Runtime` or an external OS thread without allocating on the reply path:

- `Promise<T>(Runtime& rt)` — bound to one `Runtime`.
- `Set(value)` / `Set()` — thread-safe, infallible, callable at most once (reuses an embedded `RemoteTask` node).
- `Wait()` — fiber only on `rt`, callable at most once; returns `T` (or `void`).
- `IsReady()` — returns whether `Set()` has completed.
- Must not be destroyed while a fiber is waiting on it.

```cpp
tinyio::Promise<int> p(rt_a);
TINYIO_CHECK(rt_b.Post([&] {
    // Runs on rt_b's loop; can also rt_b.Spawn(...) and call p.Set(...) from a fiber.
    p.Set(42);
}));
int value = p.Wait();  // suspends this fiber on rt_a until p.Set(...) runs
```

---

## Building and installing

### From source

The compiler is taken from `CC` / `CXX` on first configure.

```bash
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local
```

Useful CMake options:

| Option                    | Default | Description                                                     |
|---------------------------|---------|-----------------------------------------------------------------|
| `TINYIO_BUILD_SHARED`     | `OFF`   | Build a shared library instead of a static library              |
| `TINYIO_FETCH_LIBURING`   | `ON`    | Fetch and build pinned liburing 2.9 (`OFF` uses system via pkg-config) |
| `TINYIO_USE_MIMALLOC`     | `OFF`   | Link mimalloc as the global allocator (`ON` in `release` preset) |
| `TINYIO_BUILD_EXAMPLES`   | top-level | Build example programs                                        |
| `TINYIO_INSTALL_EXAMPLES` | `OFF`   | Install example binaries                                        |
| `TINYIO_BUILD_TESTS`      | top-level | Build the test suite (`ctest --preset dev`)                   |

### CMake integration

```cmake
find_package(tinyio REQUIRED)
target_link_libraries(my_app PRIVATE tinyio::tinyio)
```

The installed package provides `include/tinyio/`, `lib/libtinyio.{a,so}`, and `lib/cmake/tinyio/`. Default builds
(`TINYIO_FETCH_LIBURING=ON`) keep `<liburing.h>` private and bundle the pinned `liburing` into the installed package
(as `libtinyio_uring.a` for static builds, or linked privately with hidden symbols for shared builds), so consumers
only need `Threads`. When built with `TINYIO_FETCH_LIBURING=OFF`, `find_package(tinyio)` resolves system
`liburing >= 2.9` via `pkg-config`.

---

## License

MIT — see [LICENCE](LICENCE).
