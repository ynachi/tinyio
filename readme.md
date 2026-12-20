# tinyio

I think high perf software can be simple to understand. I built tinyio for my personal projects after 
trying out various IO libs. I was frustrated to see them as black boxes, where it was pretty hard to really 
understand the lifecycle of an io request.

Tinyio is a low-latency, thread-per-core async I/O runtime for Linux. Built on `io_uring` with stackful fibers.
It is powerful (it outperformed libs like alibaba photonos lib on disk and network IO), yet easy to know exactly what happens 
to you io requests.

---

## What it is

tinyio gives each OS thread its own `IO` event loop. Work runs inside **stackful fibers** — ordinary functions that call
blocking-looking I/O operations and suspend cooperatively while the kernel processes them. There are no coroutines, no
`co_await`, no state machines.

```
OS thread
└── IO (event loop)
    ├── fiber: accept loop
    ├── fiber: handle client A
    └── fiber: handle client B
```

Each `IO` instance is **single-threaded** — only the thread that created it may call I/O operations. Scaling is done
horizontally by spawning multiple `IO` contexts. Cross-thread dispatch is done through `Post()`; for network traffic,
multiple listeners can share one port via `SO_REUSEPORT` (`TcpListener::BindShared()`). Every push is built and tested in CI under ASan+UBSan and
TSan, plus a clang-format check.

---

## Requirements

| Item               | Minimum           | Recommended |
|--------------------|-------------------|-------------|
| Linux kernel       | 6.18              | 6.18+       |
| liburing           | 2.9               | 2.9+        |
| Compiler (x86-64)  | Clang 20 / GCC 15 | Clang 22    |
| Compiler (aarch64) | Clang 20 / GCC 16 | Clang 22    |
| C++ standard       | C++23             | —           |

The build pins liburing 2.9 and builds it in the tree; `TINYIO_FETCH_LIBURING=OFF` takes the system one through
pkg-config (still >= 2.9).

The kernel floor is set by the kernel features the runtime actually uses, not by what io_uring could do:

| Feature                                    | Needs |
|--------------------------------------------|-------|
| `IORING_SETUP_SINGLE_ISSUER`               | 6.0   |
| `IORING_SETUP_DEFER_TASKRUN`               | 6.1   |
| `IORING_SETUP_TASKRUN_FLAG`                | 5.19  |
| `IORING_ASYNC_CANCEL_ALL` / `_ANY`         | 5.19  |
| `MADV_GUARD_INSTALL`                       | 6.13  |
| Any advice on self via `process_madvise`   | 6.13  |
| `PIDFD_SELF_PROCESS` as `-10001`           | 6.17  |

`DEFER_TASKRUN` is in the default ring flags, and the shutdown path cancels every in-flight request with a single
`IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY`. Fiber stacks get their guard pages from
`process_madvise(PIDFD_SELF_PROCESS, ..., MADV_GUARD_INSTALL)`, which keeps every stack slab one VMA. The
`PIDFD_SELF_*` targets first shipped in 6.15 with `PIDFD_SELF_PROCESS = -20000`, then changed to `-10001` in 6.17;
current kernels reject the old value, so the runtime uses `-10001` and needs 6.17 at least. 6.18 is the supported
floor. There is no fallback for an older kernel; `IoOptions::guard_size = 0` turns guard pages off instead.

---

## Quick start

### Single-threaded file I/O

File reads and writes use registered buffers (`FixedBufferPool`), so the kernel DMAs directly without bounce-buffer copies. Declare the pool **before** `IO` so `~IO()` drains and unregisters buffers before the pool unmaps its memory.

```cpp
#include <fcntl.h>

#include <cstring>
#include <string_view>
#include <vector>

#include "tinyio/tinyio.hpp"
using namespace tinyio;

static Result<void> hello_fiber(IO& fio, FixedBufferPool& pool) noexcept {
    TRY_LOG_ERR(fd, fio.Open("/tmp/hello.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644),
                "open failed");
    TRY_LOG_ERR(buf, pool.Take(), "pool exhausted");

    constexpr std::string_view msg = "hello from a fiber\n";
    std::memcpy(buf.Span().data(), msg.data(), msg.size());
    TRY_LOG_ERR_VOID(fio.Write(fd, buf.Slice(0, msg.size()), 0), "write failed");

    TRY_VOID(fio.Close(std::move(fd)));
    return {};
}

int main() {
    FixedBufferPool pool(4096, 4);
    IO io(0, IoOptions{});

    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    if (auto reg = io.RegisterBuffers(iovs); !reg) {
        TINYIO_LOG(error, "register buffers failed: {}", reg.error().Message());
        return 1;
    }

    (void)io.Spawn([&pool](IO& fio) noexcept {
        if (auto res = hello_fiber(fio, pool); !res) {
            TINYIO_LOG(error, "hello failed: [{}] {}", res.error().Context(),
                       res.error().Message());
        }
    });

    io.RunUntilDone();
}
```

### Multi-threaded HTTP server

Each thread owns one `IO` instance. All threads bind the same port with `TcpListener::BindShared()`, which sets `SO_REUSEPORT`.

```cpp
#include <array>
#include <cstddef>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyio/tinyio.hpp"
using namespace tinyio;

// A static, valid HTTP/1.1 response with keep-alive
constexpr std::string_view kResponse =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 16\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
    "Hello, io_uring!";

// Handle a single client connection
static Result<void> handle_client(IO& fio, UniqueFd client_fd) noexcept {
    std::array<std::byte, 1024> buf;

    while (true) {
        TRY(r_n, fio.Recv(client_fd, buf));
        if (r_n == 0) {
            break;  // peer closed
        }

        if (auto res = fio.SendAll(client_fd, std::as_bytes(std::span{kResponse})); !res) {
            return res;
        }
    }
    return {};
}

// Accept until the runtime stops (Accept then fails with ECANCELED); each
// client gets its own fiber.
static Result<void> accept_loop(IO& fio, uint16_t port) {
    TRY(server_fd, TcpListener::BindShared(port, "0.0.0.0"));

    while (true) {
        auto client_res = fio.Accept(server_fd);
        if (!client_res) {
            if (fio.Stopping()) {
                return {};
            }
            return std::unexpected(client_res.error());
        }

        (void)fio.Spawn([client_fd = std::move(*client_res)](IO& cfio) mutable noexcept {
            if (auto res = handle_client(cfio, std::move(client_fd)); !res) {
                TINYIO_LOG(error, "client handler failed: [{}] {}", res.error().Context(),
                           res.error().Message());
            }
        });
    }
}

int main() {
    constexpr std::uint32_t num_threads = 4;
    std::vector<std::jthread> threads;
    std::vector<std::stop_source> stop_sources;

    // Parallel accept on all workers (BindShared sets SO_REUSEPORT, which lets
    // every thread bind the same port).
    for (std::uint32_t i = 0; i < num_threads; ++i) {
        stop_sources.emplace_back();
        auto st = stop_sources.back().get_token();

        threads.emplace_back([i, st] {
            IO worker(i, IoOptions{});
            (void)worker.Spawn([](IO& fio) noexcept { (void)accept_loop(fio, 8080); });
            worker.Run(st);
        });
    }

    // ... wait for SIGINT, then stop_sources[i].request_stop() for each
}
```

The full example is in `examples/tinyio/03_http_services.cc`.

---

## API

### `IO` — the event loop

```cpp
// Construction — takes a worker id and options.
IO io(0, IoOptions{});

// Register fixed-buffer regions once at startup (before Run / RunUntilDone).
Result<void> io.RegisterBuffers(std::span<const iovec> regions);

// Spawn a fiber on the owner thread (callable is placed at the top of the fiber stack).
Result<FiberId> io.Spawn([](IO& io) noexcept { ... });

// Run until all fibers and posted tasks finish.
void io.RunUntilDone();

// Run until the stop token is fired, then cancel in-flight ops and drain (terminal).
void io.Run(const std::stop_token& st);

// Yield the current fiber back to the scheduler (cooperative multitasking).
Result<void> io.Yield();

// Post a task from any thread (spawned as a fiber on the next tick).
// Returns false when full, on OOM, or stopping. All Post() calls must return before ~IO().
bool io.Post([](IO& io) noexcept { ... });
```

`IO` is not copyable and not movable. Create it where it will live.

### I/O operations

All operations must be called from inside a running fiber on the owner thread. They suspend the calling fiber until the
kernel completes the operation. At most `IoOptions::max_inflight_ops` operations may be in flight concurrently per `IO`
(submissions beyond that cap fail immediately with `EBUSY`).

```cpp
// Files (reads/writes use registered FixedRegions; FixedBuffer converts implicitly)
Result<UniqueFd>     io.Open(const char* path, int flags, mode_t mode = 0644)
Result<void>         io.Close(UniqueFd)
Result<void>         io.Close(int fd)
Result<uint32_t>     io.Read(const UniqueFd&, FixedRegion, off_t file_offset = -1, int rw_flags = 0)
Result<uint32_t>     io.Write(const UniqueFd&, ConstFixedRegion, off_t file_offset = -1, int rw_flags = 0)
Result<void>         io.Fsync(const UniqueFd&, bool datasync = false)
Result<struct statx> io.Statx(const UniqueFd&, unsigned int mask)
Result<struct statx> io.Statx(const char* path, unsigned int mask, int flags = 0)
Result<void>         io.Fallocate(const UniqueFd&, int mode, off_t offset, off_t len)
Result<void>         io.Ftruncate(const UniqueFd&, off_t len)   // kernel 6.9+
Result<void>         io.Remove(const char* path)
Result<void>         io.Rename(const char* from, const char* to, unsigned int flags = 0)

// Network
Result<UniqueFd>     io.Accept(const UniqueFd& server, int flags = SOCK_NONBLOCK | SOCK_CLOEXEC)
Result<UniqueFd>     io.Accept(const UniqueFd& server, SocketAddress& client_addr, int flags = ...)
Result<void>         io.Connect(const UniqueFd&, const SocketAddress&)
Result<uint32_t>     io.Poll(const UniqueFd&, unsigned poll_mask)
Result<uint32_t>     io.Recv(const UniqueFd&, std::span<std::byte>, int flags = 0)
Result<void>         io.RecvExact(const UniqueFd&, std::span<std::byte>, int flags = 0)   // EIO on early EOF; rejects MSG_PEEK
Result<uint32_t>     io.Send(const UniqueFd&, std::span<const std::byte>, int flags = 0)  // adds MSG_NOSIGNAL
Result<void>         io.SendAll(const UniqueFd&, std::span<const std::byte>, int flags = 0)  // adds MSG_NOSIGNAL

// Sleep
Result<void>         io.SleepForNs(std::chrono::nanoseconds)
```

### `TcpListener` — convenience socket setup

```cpp
// Bind to address + port (IPv4 or IPv6 auto-detected).
Result<UniqueFd> TcpListener::Bind(const SocketAddress& addr, int backlog = 4096);
Result<UniqueFd> TcpListener::Bind(uint16_t port, const char* ip = nullptr, int backlog = 4096);

// Same, plus SO_REUSEPORT: one listener per worker thread on a shared port.
Result<UniqueFd> TcpListener::BindShared(const SocketAddress& addr, int backlog = 4096);
Result<UniqueFd> TcpListener::BindShared(uint16_t port, const char* ip = nullptr, int backlog = 4096);
```

Both set `SO_REUSEADDR`, `TCP_NODELAY` (inherited by accepted clients) and `O_NONBLOCK`. Only `BindShared()` sets
`SO_REUSEPORT`, so a second `Bind()` on a port already in use fails with `EADDRINUSE` instead of quietly taking a share
of its connections.

### `IoOptions` — tuning

```cpp
IoOptions opts;
opts.sq_entries             = 4096;     // SQ ring size (kernel sizes CQ to 2x SQ)
opts.max_inflight_ops       = 65536;    // fixed in-flight op registry cap (~20 B/slot; EBUSY past it)
opts.stack_size             = 256*1024; // usable fiber stack size
opts.guard_size             = 4096;     // MADV_GUARD_INSTALL guard bytes below each stack (0 = off)
opts.max_idle_fibers        = 1024;     // recycled fiber pool high-water mark
opts.batch_max_size         = 128;      // max fibers resumed / remote posts drained per tick
opts.post_queue_capacity    = 4096;     // cross-thread Post() MPSC ring size (rounded to power of 2)
opts.additional_uring_flags = k_uring_default_additional_flag;
opts.sq_thread_cpu          = -1;       // -1 = no SQPOLL CPU pinning
opts.sq_thread_idle_ms      = 2000;
opts.worker_cpu_affinity    = {0};      // pin owner thread to CPU (empty = no pinning)
```

### Error handling

All I/O operations return `Result<T>` which is `std::expected<T, Error>`. `Error` is a 16-byte value
`{int code; const char* operation;}` (POSIX errno plus a static context string), supporting `ErrorCode()` for
`std::error_code` interop and direct `res.error() == std::errc::...` comparisons.

```cpp
// Manual check
auto res = io.Read(fd, buf);
if (!res) {
    // res.error().Value()   — errno value
    // res.error().Message() — human-readable string
    // res.error().Context() — operation name, e.g. "read"
}

// Rust ?-style propagation: bind the value, propagate the error on failure.
TRY(n, io.Read(fd, buf));  // n is the unwrapped value; the error returns to the caller
TINYIO_LOG(info, "read {} bytes", n);
TRY_VOID(io.Fsync(fd));    // Result<void>: just propagate
```

### Fixed buffer pools

`FixedBufferPool` maps a 2 MiB-aligned (`MADV_HUGEPAGE`) region split into fixed-size slots (power of two >= 4096 that
divides 1 GiB) and exports 1 GiB `iovec` chunks for one-time registration with `IO::RegisterBuffers()`. File `Read` and
`Write` execute `IORING_OP_READ_FIXED` / `IORING_OP_WRITE_FIXED` so the kernel DMAs directly without bounce buffers.

Declare owning `FixedBufferPool`(s) **before** `IO` so `~IO()` cancels/drains any in-flight DMA and unregisters buffers
before `~FixedBufferPool()` unmaps the backing pages. Pools and `FixedBuffer` leases are single-threaded (owner-thread
only).

```cpp
FixedBufferPool small_pool(4096, 512);
FixedBufferPool large_pool(65536, 64);
IO io(0, IoOptions{});

std::vector<iovec> iovs;
small_pool.AppendRegions(iovs);
large_pool.AppendRegions(iovs);
TRY_VOID(io.RegisterBuffers(iovs));

// Inside a fiber on io's owner thread:
TRY(buf, small_pool.Take());               // LIFO lease; EAGAIN when exhausted
TRY(n, io.Read(fd, buf, 0));               // whole slot (implicit FixedRegion)
TRY_VOID(io.Write(fd, buf.Slice(0, n), 0));
// buf returns its slot to small_pool on destruction (or explicit buf.Release())
```

### Synchronization (`Baton`, `Latch`, `Semaphore`, `Mutex`)

tinyio provides zero-allocation, fiber-aware synchronization primitives (`src/tinyio/runtime/fiber_sync.hpp`) that park
the calling fiber on stack-resident intrusive wait nodes without blocking the OS thread. All primitives belong to a
single `IO` instance (owner-thread only).

- **`Baton`** — one-shot notification (`Wait()`, `TryWait()`, idempotent `Post()`).
- **`Latch`** — countdown barrier (`CountDown(n = 1)`, `Wait()`) for fan-out / fan-in concurrency.
- **`Semaphore`** — counting concurrency gate (`Acquire()`, `TryAcquire()`, `Release()`).
- **`Mutex`** — fiber mutual exclusion (`Lock()`, `TryLock()`, `Unlock()`, RAII `ScopedLock()`).

```cpp
tinyio::Mutex mu(io);
tinyio::Latch done(io, 2);
int total = 0;

for (int i = 0; i < 2; ++i) {
    (void)io.Spawn([&](IO&) noexcept {
        {
            auto lock = mu.ScopedLock();
            ++total;
        }
        done.CountDown();
    });
}
done.Wait();  // suspends this fiber until both workers call CountDown()
```

### Cross-thread dispatch

```cpp
// From any thread — enqueues a callable into a bounded MPSC ring and wakes the
// owner thread via eventfd only if it is currently sleeping. The callable runs
// inside its own newly spawned fiber on the target IO's next tick.
bool ok = io.Post([client_fd = std::move(fd)](IO& fio) mutable noexcept {
    (void)handle_client(fio, std::move(client_fd));
});
// ok == false when full, on OOM, or stopping. All Post() calls must return before ~IO().
```

---

## Building

### From source

The compiler comes from the `CC` / `CXX` environment variables on first configure.

```bash
# Configure and build (debug, tests enabled)
cmake --preset dev
cmake --build --preset dev

# Run tests
ctest --preset dev

# Release build
cmake --preset release
cmake --build --preset release
```

Build output lands in `build/<preset>`. There is also a make wrapper for the common tasks: `make dev`, `make asan`,
`make tsan`, `make release` (configure + build + test), `make check` (asan + tsan, what CI runs), `make t T=<pattern>`
(run matching tests), `make fmt` / `make fmt-check`.

### CMake integration

```cmake
find_package(tinyio REQUIRED)
target_link_libraries(my_app PRIVATE tinyio::tinyio)
```

The installed package needs only Threads and a system liburing >= 2.9 (found through pkg-config).

---

## Testing in containers

Tests require a Linux 6.18+ kernel with `io_uring` and `process_madvise(..., MADV_GUARD_INSTALL)`. The `docker/`
directory and `Makefile` provide a pinned toolchain container. A container shares its host's kernel, so it works on a
Linux 6.18+ host, or on macOS through a Linux VM (OrbStack, Docker Desktop, …) only when that VM's kernel is 6.18+.
Check before building:

```bash
docker run --rm ubuntu:24.04 uname -r
```

### Image and runtime flags

`docker/Dockerfile` builds the `tinyio-dev` image (Ubuntu 24.04 with Clang 20, `clang-format-20`, `clang-tidy-20`,
Ninja, `ccache`, `mold`, `gdb`, and `wrk`). `liburing` 2.9, GoogleTest, and `mimalloc` are fetched during CMake configure.

The `Makefile` mounts the repository at `/src`, puts container builds into `./build-docker` (so host `./build` and
container CMake caches never collide), caches compiler objects in `~/.cache/tinyio-ccache`, and passes:

- `--security-opt seccomp=unconfined` so `io_uring` and `process_madvise` syscalls are allowed
- `--ulimit memlock=-1` so `io_uring` rings and pinned fixed-buffer pools do not hit Docker's 8 MB default `RLIMIT_MEMLOCK`

### Common commands

```bash
# Build, test, and format-check inside tinyio-dev (builds the image on first run)
make docker-dev          # Debug preset: configure, build, and run tests
make docker-check        # ASan + UBSan and TSan (CI also runs docker-release and docker-fmt-check)
make docker-release      # RelWithDebInfo + mimalloc + benchmark binaries
make docker-fmt-check    # Verify clang-format across tracked C++ files
make docker-fmt          # Reformat tracked C++ files in place
make docker-t T=StackArena  # Run matching tests in the dev build

# Interactive shell / rebuild the toolchain image
make docker-shell
make docker-image
```

---

## Running under sanitizers

The build has two sanitizer profiles, one CMake preset each:

```bash
cmake --workflow --preset asan   # AddressSanitizer + UndefinedBehaviorSanitizer
cmake --workflow --preset tsan   # ThreadSanitizer
```

Each configures, builds and runs the full test suite. The underlying cache variable is
`TINYIO_SANITIZER` (`none` | `address` | `thread`) if you configure manually. ASan and TSan are mutually exclusive;
UBSan is not separate — the `address` profile carries it.

### ASan (AddressSanitizer + UBSan)

Catches heap/stack overflows, use-after-free, double-free, plus signed overflow, misaligned access and shift UB.

```bash
cmake --preset asan
cmake --build --preset asan
ctest --preset asan
```

The fiber context switch calls `__sanitizer_start_switch_fiber` / `__sanitizer_finish_switch_fiber` so ASAN understands
stack ownership. If you see false positives on context-switch frames, verify those hooks are present in
`src/tinyio/detail/sanitizer_hooks.hpp`.

### TSAN (ThreadSanitizer)

Catches data races on the `Post()` / MPSC queue cross-thread path.

```bash
cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan
```

The fiber switch calls `__tsan_create_fiber` / `__tsan_switch_to_fiber` so TSAN knows fiber switches are not races.

### Valgrind

Slower but catches memory leaks and use of uninitialised values that sanitizers miss, including leaked `mmap` regions
from stack allocation.

```bash
# Build without sanitizers, with debug info
cmake --preset dev
cmake --build --preset dev

valgrind \
  --tool=memcheck \
  --leak-check=full \
  --track-origins=yes \
  --error-exitcode=1 \
  -- ./build/dev/tests/tinyio/<test_binary>
```

Fiber stacks are automatically registered and deregistered with `VALGRIND_STACK_REGISTER` /
`VALGRIND_STACK_DEREGISTER` in `src/tinyio/detail/stack.cc` when `<valgrind/valgrind.h>` is available at build time.

Valgrind does not support `MADV_GUARD_INSTALL`, which every guarded fiber stack needs, so run code under it with
`IoOptions::guard_size = 0`. The test binaries use the default guard size and are not set up for Valgrind: expect
their spawns to fail there.

---

## Architecture notes

- **No migration**: a fiber never moves to another `IO` instance. The `IO*` in each fiber is stable for its lifetime.
- **Single issuer**: `IORING_SETUP_SINGLE_ISSUER` is always set. Only the owner thread may submit SQEs. The destructor
  calls `std::abort()` if destroyed from the wrong thread with live work.
- **Deferred task run**: `IORING_SETUP_DEFER_TASKRUN` is on by default. Kernel `task_work` completions run only when the
  loop enters the kernel (`io_uring_submit_and_wait` / `io_uring_submit_and_get_events`), keeping fiber execution free
  of unexpected kernel re-entry.
- **Generation-tagged `OpRegistry`**: in-flight `io_uring` operations are tracked in a pre-allocated fixed-capacity
  `OpRegistry` (`IoOptions::max_inflight_ops`, 16 bytes per `Op` slot) indexed by 64-bit `(generation << 32) | slot_id`
  `OpToken`s in `sqe->user_data` rather than raw `Fiber*` pointers.
- **Slab stack arena & fiber recycling**: fiber stacks are carved from `StackArena` slabs (`MAP_NORESERVE` +
  `MADV_NOHUGEPAGE`, one VMA per slab) with guard pages installed lazily in batches via
  `process_madvise(..., MADV_GUARD_INSTALL)` and `Fiber` control blocks embedded above `stack.high`. Finished fibers are
  pooled in `idle_fibers_` up to `max_idle_fibers`; returned arena slots receive `MADV_FREE` and extra empty slabs are
  unmapped (keeping at most one warm empty slab).
- **Cancellation**: when a stop token fires, all in-flight operations are cancelled with a single
  `IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY` SQE and waiting fibers resume with `ECANCELED`. New I/O submissions
  return `ECANCELED` immediately without touching the ring.

---

## License

MIT — see `LICENCE`.
