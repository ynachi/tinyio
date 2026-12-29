# tinyio — agent working notes

## Build

The build machinery mirrors kio's: one preset per sanitizer profile, one make
command per task.

| Command | What it does |
|---------|--------------|
| `make dev` | configure + build + test the debug preset |
| `make asan` / `make tsan` | the same with AddressSanitizer / ThreadSanitizer |
| `make release` | `RelWithDebInfo`, mimalloc, benchmark server — the only build you measure |
| `make check` | asan + tsan (CI also runs release and fmt-check) |
| `make t T=<pattern>` | run the matching tests in the dev build |
| `make bench` | build the release benchmark server only |
| `make fmt` / `make fmt-check` | clang-format (v23, the version the toolchain image pins) |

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
