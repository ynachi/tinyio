# tinyio — agent working notes

## Build

The build machinery mirrors kio's: one preset per sanitizer profile, one make
command per task.

| Command | What it does |
|---------|--------------|
| `make dev` | configure + build + test the debug preset |
| `make asan` / `make tsan` | the same with AddressSanitizer / ThreadSanitizer |
| `make release` | `RelWithDebInfo`, mimalloc, benchmark server — the only build you measure |
| `make check` | asan + tsan, i.e. what CI runs before a merge |
| `make t T=<pattern>` | run the matching tests in the dev build |
| `make bench` | build the release benchmark server only |
| `make fmt` / `make fmt-check` | clang-format (v20, the version the toolchain image pins) |

- Presets live in `CMakePresets.json`; the build tree is `build/<preset>`.
- The library, the tests and the examples all compile with
  `-Wall -Wextra -Wconversion -Wpedantic -Wshadow -Wsign-conversion -Werror`
  (`cmake/TinyioWarnings.cmake`). New code has to satisfy that set.
- tinyio is Linux-only (liburing, and x86_64 / aarch64 only: the fiber
  context switch is hand-written assembly in `src/tinyio/context.S`);
  verify on a Linux box, not on macOS.
- Every dependency is declared in `cmake/TinyioDependencies.cmake` and
  nowhere else. Fetched: liburing, googletest, and mimalloc when enabled. No
  other third-party libraries are required at runtime or build time.
- The pinned liburing is downloaded and configured during CMake configure, so
  `<liburing.h>` resolves for an IDE before the first build.
- One library target, `tinyio::tinyio`: static by default, shared with
  `TINYIO_BUILD_SHARED=ON`. Its headers are a `FILE_SET HEADERS` in
  `src/tinyio/CMakeLists.txt`, so a new header goes on that list.

## Layout

`src/tinyio/` is a flat directory holding the umbrella `tinyio.hpp` alongside
all headers and implementations (all in `namespace tinyio`):

- `runtime.{hpp,cpp}` — the `Runtime` class: fiber scheduler, `io_uring` event
  loop, buffer pool slots, and async I/O operations (`Open`, `Accept`,
  `Connect`, `Close`, `Read`, `Write`, `Fdatasync`).
- `uring.hpp` — `detail::Uring`, `RingConfig`, `UringID`, and the cross-thread
  `eventfd` wakeup.
- `fixed_buffer.{hpp,cpp}` — `SizeClass`, `BufferPoolConfig`, `FixedBuffer`
  (move-only RAII lease), and `BufferArena`.
- `fd.hpp`, `net.{hpp,cpp}` — `UniqueFd`, compact 32-byte `SocketAddress`, and
  `TcpListen`.
- `context.{hpp,cpp,S}`, `stack.hpp`, `stack_arena.{hpp,cpp}`, `fiber.{hpp,cpp}`,
  `fiber_list.hpp` — stack switching, guarded fiber stacks, and intrusive fiber
  lists.
- `result.hpp`, `check.hpp`, `logging.{hpp,cpp}` — `Result<T>`, `TINYIO_CHECK`,
  `TINYIO_LOG`, and `TINYIO_FATAL`.

Every project header is included by its rooted path, `"tinyio/result.hpp"` or
`"tinyio/runtime.hpp"`, never relative to the including file. The source tree
under `src/` and the installed tree under `include/` have the same shape, so
the same include line resolves in both.

## Installing

`cmake --install build/<preset> --prefix <dir>` produces:

- `include/tinyio/` — the public headers plus the generated `version.h`.
  `tinyio.hpp` is the umbrella header.
- `lib/libtinyio.{a,so}` and `lib/cmake/tinyio/` — the library and its CMake
  package.

A consumer needs nothing but the prefix:

```cmake
find_package(tinyio REQUIRED)
target_link_libraries(app PRIVATE tinyio::tinyio)
```

The package pulls Threads and liburing (>= 2.9, from the system, through
pkg-config) in with `find_dependency()`. Note that it asks for a **system**
liburing, not the pinned 2.9 the build tree compiles against: the pinned one
lives in the build tree and cannot be relocated. The shared flavour exports
every symbol — tinyio has no export macros on its public API yet, so hidden
visibility would leave the `.so` with nothing to link against.

## Errors and logging

### Errors

`src/tinyio/result.hpp` defines `Result<T>` as `std::expected<T, std::errc>`,
with helpers `Err(std::errc)`, `Errno(int)` (for positive POSIX errnos such as
`errno` or `-cqe->res`), and `ErrorMessage(std::errc)`.

```cpp
auto listener = TcpListen(*SocketAddress::V4(8080));
if (!listener) {
    TINYIO_LOG(error, "listen failed: {}", ErrorMessage(listener.error()));
    return Err(listener.error());
}
```

### Logging

tinyio ships a zero-dependency `std::format`-based logger in
`src/tinyio/logging.{hpp,cpp}` and cold out-of-line checks in
`src/tinyio/check.hpp`:

- `TINYIO_LOG(level, fmt, ...)` logs at `debug`, `info`, `warn`, or `error`.
  `fatal` and `off` are rejected at compile time — use `TINYIO_FATAL(...)` for
  fatal aborts. The level check runs before arguments are evaluated, and
  formatting is type-erased to a bounded stack buffer emitted in one
  `::write(STDERR_FILENO, ...)` call (zero heap allocations, no stderr mutex).
- `TINYIO_FATAL(fmt, ...)` and `TINYIO_CHECK(cond) << ...` invoke any installed
  `LogHandler` with `LogLevel::fatal`, write `[FATAL] <basename>:<line>: <msg>`
  and a stack trace to `stderr`, and terminate via `std::abort()`.
- The default level is `LogLevel::warn` (runtime libraries stay quiet on happy
  paths). Applications customize level and handler with `SetLogLevel()` and
  `SetLogHandler()`.
- `check.hpp` defines `TINYIO_CHECK(...)` only — public headers never define an
  unprefixed `CHECK` macro. `CheckFailure` is heap-allocated inside a cold
  `noinline` factory so 64 KiB fiber stacks pay zero stack-frame cost.

### Stack traces

`Fatal()` prints a stack trace on fatal errors and `TINYIO_CHECK` failures,
from `std::stacktrace` when the standard library links it and falling back to
heap-free POSIX `backtrace_symbols_fd()` otherwise (or on allocation failure).
`cmake/TinyioToolchain.cmake` probes `std::stacktrace` at configure time (first
bare, then with `-lstdc++exp`) and sets `TINYIO_HAVE_STD_STACKTRACE` privately
on `tinyio` so no reserved standard macro leaks into consumer builds.
Executables in top-level builds are linked with `-rdynamic` so symbols are
visible in the dynamic symbol table.

## Performance work: tinyio is the baseline

**tinyio is the subject and the reference point of this project's performance
work. Compare tinyio against itself — never tinyio against kio, coro_io, or any
other library.** A "before/after" pair of tinyio builds is the only comparison
worth running; a cross-library table is not, and does not answer the question
being asked.

Concretely, when measuring a change to tinyio:

- Build two tinyio variants (baseline vs candidate) and A/B **only** those.
- The baseline is the current tree, including the resume-then-submit-then-reap
  loop.
- kio, coro_io and fio stay as **device/hardware controls**, not competitors:
  fio for the raw NVMe ceiling, the others only as a sanity reference if a
  number needs an outside yardstick. They are never the "other arm" of the
  experiment.
- Interleave baseline and candidate round-by-round, never all of one arm
  then all of the other, and compare arms paired per round rather than by
  un-paired medians over rounds.
- Use a **pre-created fixed data file** for disk runs, recreated immediately
  before the run: NVMe SLC caching makes a stale file read about twice as
  slow, which silently invalidates every absolute number.

## Fixed buffers

Fixed buffers are predefined power-of-two size classes (`SizeClass`: `K4`,
`K16`, `K64`, `K256`, `M1`) laid out largest-first inside a single 2 MiB-aligned
`BufferArena` mapping with `MADV_HUGEPAGE`, registered once with the ring at
`Runtime` construction via `io_uring_register_buffers()`.

```cpp
RuntimeConfig cfg;
cfg.buffer_pools.Set(SizeClass::K4, 256);
Runtime rt(UringID{0}, cfg);

// Inside a fiber
auto buf = rt.GetBuffer(SizeClass::K4);  // non-blocking O(1) LIFO, std::nullopt when empty
if (buf) {
    auto n = rt.Read(fd, *buf, buf->Size(), 0);
}
// slot returns to the runtime when FixedBuffer is destroyed
```

Invariants worth knowing before touching this code:

- **Largest-first single mapping, <= 1 GiB chunks.** Every class size is a power
  of two dividing both the next larger class and 1 GiB, so there is no padding
  between classes, no slot ever straddles a 1 GiB registered iovec boundary, and
  `buf_index` is simply `byte_offset >> 30`.
- **2 MiB-aligned base and `MADV_HUGEPAGE`d length**, registering only the exact
  slot bytes (`total_bytes_`) so tail padding is not pinned.
- **Registered pages are pinned.** Without `CAP_IPC_LOCK` they count against
  `RLIMIT_MEMLOCK` (`ulimit -l`); past it the constructor throws `ENOMEM` with
  the hint.
- **Non-blocking acquire only.** `Runtime::GetBuffer(SizeClass)` returns
  `std::optional<FixedBuffer>` and never parks the fiber.
- **Leases must not outlive the `Runtime`.** `~Runtime()` `TINYIO_CHECK`s that
  every class's `free_top == capacity`. `buffers_` is declared before `ring_`
  so `~Uring()` tears down the ring and drops kernel pins before `BufferArena`
  unmaps.
- **`Read`/`Write` only take `const UniqueFd&` and registered `FixedBuffer`
  slots** (`IORING_OP_READ_FIXED` / `IORING_OP_WRITE_FIXED`), with an optional
  `buf_off` parameter (`buf_off + len <= buf.Size()`, TINYIO_CHECK in debug).

## Known knobs

- **Runtime rules** (documented at the top of `src/tinyio/runtime.hpp`):
  1. Only `Resume()` writes `current_`.
  2. A fiber never leaves an I/O call before its CQE arrives.
  3. Only the scheduler recycles a stack, after `done`.
  4. A fiber is in at most one list at a time.
  5. A `Runtime` never moves: fibers point to it.
  6. Reserve every SQE before preparing the first one.
- The loop is resume, then submit, then reap.
- Ring flags (`k_uring_flags` in `src/tinyio/uring.hpp`):
  `CLAMP | R_DISABLED | NO_SQARRAY | SUBMIT_ALL | SINGLE_ISSUER | DEFER_TASKRUN | TASKRUN_FLAG | CQSIZE`.
  Note it does **not** include `IORING_SETUP_COOP_TASKRUN`: the kernel rejects
  `TASKRUN_FLAG` without `COOP_TASKRUN` unless `DEFER_TASKRUN` is also set.
- **Keep `IORING_ENTER_GETEVENTS` on the non-blocking submit path whenever
  `DEFER_TASKRUN` is set** (`SubmitRing()` calls
  `io_uring_submit_and_get_events()` when SQEs are ready so `task_work`
  completions flush without waiting a full tick).
- **Listeners do not set `O_NONBLOCK`.** `io_uring` executes socket operations
  asynchronously without it, whereas `O_NONBLOCK` causes `IORING_OP_READ_FIXED`
  / `WRITE_FIXED` on sockets or pipes to return `EAGAIN` immediately instead of
  parking the fiber.
- **The kernel floor is 6.18**, and it is not negotiable: zero-VMA-split
  guarded fiber stacks use `process_madvise(PIDFD_SELF_PROCESS, ...,
  MADV_GUARD_INSTALL)`. `MADV_GUARD_INSTALL` and any advice on self need
  6.13, and the `PIDFD_SELF_*` targets need 6.15. The value matters too:
  6.15 and 6.16 define `PIDFD_SELF_PROCESS` as `-20000`, 6.17 redefined it
  to `-10001`, and current kernels treat `-20000` as a plain fd (`EBADF`).
  `stack_arena.cpp` therefore hard-codes `-10001` and never takes the macro from
  the installed headers, which can be older than the running kernel.
  `DEFER_TASKRUN` is in the default flags (6.1). There is no fallback for an
  older kernel — raise the documented minimum instead.
- Always run the test suite (`ctest`) against a change to the event loop;
  the shutdown/stop-token paths are where loop reordering breaks.
