# RFC 0001: `tinystore` — Architecture Specification

Status: **DRAFT** — 2026-11-30

An embedded, multi-modal, transactional storage engine built natively on [`tinyio`](../../src/tinyio/tinyio.hpp), combining UStore's architectural ideas (128-bit `UUIDv7` word-comparable keys, Arrow-compatible SoA batching, C99 single-struct ABI, two-phase `Stage` $\rightarrow$ `Commit` MVCC, and $O(1)$ random sampling) with `tinyio`'s cooperative stackful fibers and `O_DIRECT` + `FixedBufferPool` NVMe pipeline.

---

## 1. Design Decisions Summary

| Area | Chosen Design | Rationale |
| :--- | :--- | :--- |
| **Repo & Target** | Opt-in `src/tinystore/` (`TINYIO_BUILD_STORE=ON`) | Shares [`TinyioWarnings.cmake`](../../cmake/TinyioWarnings.cmake), presets, and `make check` (`ASan` + `TSan`) with zero cross-repo churn. |
| **Concurrency** | Shared-nothing `StoreShard(tinyio::IO&)` + `Coordinator` | Matches `IORING_SETUP_SINGLE_ISSUER`: zero mutexes or atomic CAS inside a shard; embeddable directly on a caller's `IO&`. |
| **Keys & Routing** | `UUIDv7`-native `(collection_id: u64, key: u128)` (big-endian words) | Chronological word order (`hi`, `lo`); `FullHash` spreads live `UUIDv7` writes across all shards without a tail hotspot, while `High64Hash` co-locates vertex/entity keys. |
| **Core Engine** | KV-Separated LSM-Tree + Unified WAL/Blob Log | Inline values $\le 256\text{ B}$ in SSTable blocks; $> 256\text{ B}$ stay in `64 MiB` Log Segments (`1.0x` blob write amp, `1` `RWF_DSYNC` per batch). |
| **Disk I/O (`BlockIo`)** | `4 KiB`-aligned `O_DIRECT`-first + ~100 LOC `BlockIo` seam | `Direct` default (`Read`/`Write` over `FixedBufferPool`), `Buffered` (`tmpfs`), and `SimDisk` for deterministic crash tests. |
| **Memory Hierarchy** | SIMD B-Tree MemTable + Pinned Fuse Filters/Fences + SIEVE Cache | ~1.3 B/key pinned RAM guarantees **$\le 1$ NVMe IOP** per cold inline point read or `sample()`; SIEVE uses unpinned `MADV_HUGEPAGE` slabs. |
| **Transactions** | Multi-shard MVCC + Two-Phase `Stage` $\rightarrow$ `Commit` | Default Serializable OCC (opt-in Snapshot Isolation); Percolator-style Primary-Shard commit record avoids a separate coordinator WAL. |
| **Modalities** | Pluggable `MergeOperator` (`Put`, `Delete`, `Merge`) | v1 ships **Blobs/Strings**, **Pages (`4 KiB`)**, and **Graphs** (sorted adjacency delta merge); **Document** patches layer next on the same hook. |
| **Public APIs** | C++23 Fiber-Native API + C99 One-Struct-Per-Call ABI (both v1) | Shared Arrow-style SoA/Tape + reusable `Arena` ownership; zero per-key heap allocations across C++, Rust, Python, and Go. |

---

## 2. System Topology & Threading Model

```mermaid
flowchart TD
    subgraph Callers["Application / Bindings"]
        CPP["C++23 Fiber Caller (inside tinyio::IO)"]
        C99["C99 Struct ABI / Rust / Python (external OS thread)"]
    end

    subgraph Coord["Store Coordinator (Stateless Router)"]
        Router["Shard Partitioner (FullHash | High64Hash) + 2PC Driver"]
    end

    subgraph Shards["Shared-Nothing Shards (1 Thread + 1 tinyio::IO per Shard)"]
        S0["StoreShard 0 (IO #0)\nSIMD B-Tree MemTable\nSIEVE Hugepage Cache\nPinned Fuse Filters & Fences\nGroup-Commit Log + Compaction Fibers"]
        S1["StoreShard 1 (IO #1)\nSIMD B-Tree MemTable\nSIEVE Hugepage Cache\nPinned Fuse Filters & Fences\nGroup-Commit Log + Compaction Fibers"]
        SN["StoreShard N-1 (IO #N-1)\n..."]
    end

    NVMe[("NVMe Filesystem (4 KiB Aligned)\nLog Segments (WAL + Blobs) & SSTables")]

    CPP -->|"Direct call (same IO) or Latch fan-out"| Router
    C99 -->|"IO::Post + std::atomic::wait"| Router
    Router -->|"Shard 0 sub-batch"| S0
    Router -->|"Shard 1 sub-batch"| S1
    Router -->|"Shard N-1 sub-batch"| SN
    S0 -->|"O_DIRECT Read / Write"| NVMe
    S1 -->|"O_DIRECT Read / Write"| NVMe
    SN -->|"O_DIRECT Read / Write"| NVMe
```

> [!IMPORTANT]
> **Bounded `FixedBufferPool` Rule:** Each shard's [`IoOptions::buffer_pools`](../../src/tinyio/runtime/runtime.hpp) is sized strictly for **in-flight NVMe queue depth** (e.g., `256 x 4 KiB` for point reads + `16 x 256 KiB` for log/compaction flushes $\approx 5\text{ MiB}$ pinned per shard), never for the multi-GB Block Cache. Cold reads DMA into a `FixedBuffer` slot, copy into an unpinned `2 MiB` `MADV_HUGEPAGE` SIEVE frame, and immediately release the `FixedBuffer` lease so fibers never deadlock on exhausted pinned memory or hit `RLIMIT_MEMLOCK`.

### 2.1 `UUIDv7` Key Model & LSM Fast Paths

`Key128` (`struct { uint64_t hi; uint64_t lo; }`, compared as unsigned big-endian machine words) accepts any 128-bit identifier, with **RFC 9562 `UUIDv7`** as the default first-class key format:

```text
  key.hi: [ 48-bit unix_ts_ms | 4b ver (0111) | 12-bit sub-ms monotonic seq ]
  key.lo: [ 2b var (10) | 14-bit shard_id     | 48-bit CSPRNG / counter     ]
```

Using `UUIDv7` end-to-end unlocks four concrete wins across the engine:
1. **Zero-Lock Key Generation:** Each `StoreShard` owns a thread-local `Uuid7Generator` embedding its `shard_id`, minting strictly monotonic, globally unique keys in nanoseconds without cross-core atomics.
2. **No Tail-Shard Hotspot (`FullHash` + Sorted Shard LSM):** Range-partitioning `UUIDv7` across shards would funnel 100% of live writes onto a single "latest-timestamp" shard. Hashing all 128 bits (`FullHash`) distributes live `UUIDv7` writes evenly across all $N$ `tinyio::IO` cores, while *within* each shard keys remain sorted chronologically (`key.hi`, `key.lo`) so time-window scans `[uuid7(t0), uuid7(t1))` execute in parallel across shards and merge in an $N$-way heap. (Entity-scoped schemas like graphs or per-tenant event streams use `High64Hash` on `{entity_u64, ts_seq_u64}` to keep per-entity history on one shard.)
3. **Rightmost-Leaf MemTable Fast Path:** Monotonic `UUIDv7` arrivals hit a cached rightmost leaf cursor in the shard's SIMD B-Tree (`key > max_key`) and split asymmetrically (~95/5 instead of 50/50), maximizing L1 cache hits and MemTable density.
4. **Zero-I/O "Trivial Move" Compaction:** Append-mostly `UUIDv7` streams produce L0 SSTables with disjoint `[min_key, max_key]` key intervals, allowing compaction to promote SSTables down levels via manifest metadata updates without rewriting blocks on NVMe.

---

## 3. On-Disk Formats (`4 KiB` Sector Aligned)

Every file is strictly private to one `StoreShard` (`<db_path>/shard_<id>/`), eliminating cross-thread file locking.

### 3.1 Unified WAL / Blob Log Segment (`log_<seg_id>.seg`, `64 MiB` target)

Every write batch is framed into `4 KiB`-aligned sectors and flushed once with `IO::Write(..., RWF_DSYNC)`:

```text
+-----------------------------------------------------------------------+
| 4 KiB Sector Header (16 B): crc32c (4B) | batch_seq (8B) | used (2B) | flags (2B)
+-----------------------------------------------------------------------+
| Packed Records:                                                       |
|   [op_tag: 1B] [val_len: 4B] [collection: 8B] [key_hi: 8B] [key_lo: 8B] [payload...]
|   (op_tag = PUT | DELETE | MERGE | TXN_STAGE | TXN_COMMIT | TXN_ABORT)|
+-----------------------------------------------------------------------+
| Zero-padding to next 4 KiB boundary (recycled if tail coalesces)      |
+-----------------------------------------------------------------------+
```

* **Inline values ($\le 256\text{ B}$):** Copied into the shard's SIMD B-Tree MemTable arena. Once that MemTable flushes to an L0 SSTable, small values live inside SSTable blocks; if a sealed Log Segment holds `live_blobs == 0`, the segment file is unlinked/recycled immediately with **zero GC**.
* **Large values ($> 256\text{ B}$):** Written to the Log Segment as `4 KiB`-aligned extents (or sub-sector slices); the MemTable and resulting L0 SSTable store only a 24-byte `LogAddr`:
  ```cpp
  struct LogAddr {
      uint64_t offset;      // byte offset inside segment
      uint32_t segment_id;  // log_<seg_id>.seg
      uint32_t length;      // exact byte length
      uint32_t crc32c;      // end-to-end payload checksum
      uint32_t reserved;
  };
  ```
* **Segment Garbage Collection:** Each shard tracks `live_blob_bytes` per sealed `segment_id`. Background GC fibers (throttled via [`FiberSemaphore`](../../src/tinyio/runtime/fiber_sync.hpp)) scan segments below ~50% live utilization, check key liveness in the LSM, rewrite still-live blobs through the active log, and reclaim space (or punch holes mid-segment via `IO::Fallocate`).

### 3.2 SIMD SoA SSTable (`sst_<id>.sst`)

Data blocks are `4 KiB` (default; `16 KiB` configurable per collection) with a **Struct-of-Arrays (SoA)** layout so AVX2 / AVX-512 / NEON instructions probe contiguous keys without touching metadata or values:

```text
+=======================================================================+
| Block Header (16 B): num_entries (2B) | inline_tail_off (2B) | crc32c (4B) | ...
+-----------------------------------------------------------------------+
| Key Column (SoA, 16B aligned):                                        |
|   key_hi[0..N-1] (uint64_t[N])   -- big-endian high words             |
|   key_lo[0..N-1] (uint64_t[N])   -- big-endian low words              |
|   collection[0..N-1] (uint64_t[N], omitted when block is homogeneous) |
+-----------------------------------------------------------------------+
| Slot Directory (16B x N):                                             |
|   seq_and_op (uint64_t: 56-bit seqno | 8-bit OpKind/InlineFlag)       |
|   loc        (uint64_t: [offset:16 | len:16] if inline,               |
|                         or offset into tail LogAddr[24B] if blob)     |
+-----------------------------------------------------------------------+
| Free / Padding Gap                                                    |
+-----------------------------------------------------------------------+
| Tail Payload Arena (grows downward from 4096):                        |
|   Inline bytes (<= 256B) and 24-byte LogAddr descriptors              |
+=======================================================================+
```

* **Pinned SST Metadata in Shard RAM (~1.3 bytes/key):**
  1. **Binary Fuse Filter (8-bit / 9-bit):** Rejects ~99.6% of negative SST probes in 3 cache-resident lookups.
  2. **SIMD Fence Table:** Contiguous `(collection_u64, max_key_u128, live_weight_u32)` per `4 KiB` block.
  * **Result:** Every cold point lookup of an inline value issues **at most 1 NVMe `Read`**. Every weighted random `Sample()` selects an SST block in $O(\log B)$ in RAM and issues **1 NVMe `Read`** (with fast rejection retry if shadowed by a newer level/tombstone).

---

## 4. Transactions & Two-Phase `Stage` $\rightarrow$ `Commit`

```mermaid
sequenceDiagram
    participant App as Caller / Sidecar Index (e.g. Vector HNSW)
    participant Coord as Coordinator
    participant P as Primary Shard (IO #p)
    participant S as Secondary Shard (IO #s)

    App->>Coord: txn.Stage()
    par Validate & Prepare per touched shard
        Coord->>P: Validate OCC Read/Write Sets + Reserve Keys + Group-Commit WAL(TXN_STAGE)
        Coord->>S: Validate OCC Read/Write Sets + Reserve Keys + Group-Commit WAL(TXN_STAGE, primary=p)
    end
    P-->>Coord: StageOK(prep_seq_p)
    S-->>Coord: StageOK(prep_seq_s)
    Coord-->>App: StageTicket(commit_seq = max(prep_seqs))

    Note over App: External engine / sidecar applies update before visibility flips

    App->>Coord: txn.Commit(StageTicket)
    Coord->>P: Group-Commit WAL(TXN_COMMIT, commit_seq) + Apply MemTable + Unreserve
    P-->>Coord: Durable
    Coord->>S: Apply MemTable(commit_seq) + Async WAL(TXN_COMMIT) + Unreserve
    Coord-->>App: CommitOK
```

* **Fast Path (1-shard, 1-step `Commit`):** Fuses `Stage + Commit` into a **single** `TXN_COMMIT` record in that shard's group-commit WAL (`Baton`-parked fiber batching all concurrent writers arriving during the previous `Write` flight).
* **Crash Recovery without a Coordinator Log:** On restart, shards replay sealed/active Log Segments. Any `TXN_STAGE` record without a matching `TXN_COMMIT` queries `primary_shard`: if `TXN_COMMIT(txn_id)` is durable in `primary_shard`'s log, all shards roll forward; otherwise all shards discard the staged batch.

---

## 5. Multi-Modal Layer & Merge Operators

All modalities share the `(collection_u64, key_u128)` storage kernel and a deterministic per-collection `MergeOperator`:

```cpp
class MergeOperator {
public:
    virtual ~MergeOperator() = default;
    // Folds base_value (or nullopt if absent/deleted) + chronological operands -> merged bytes in Arena
    virtual Result<std::span<const std::byte>> FullMerge(
        Key128 key,
        std::optional<std::span<const std::byte>> base_value,
        std::span<const std::span<const std::byte>> operands,
        Arena& out) const noexcept = 0;

    // Folds two consecutive delta operands during MemTable/L0-L1 compaction when base isn't reached
    virtual Result<std::span<const std::byte>> PartialMerge(
        Key128 key,
        std::span<const std::byte> older_op,
        std::span<const std::byte> newer_op,
        Arena& out) const noexcept = 0;
};
```

1. **Strings & Blobs (v1):** `Put` / `Delete` / `Get` / `Scan` / `Sample`. Multi-megabyte streaming blobs optionally chunk across `{blob_id_u96, chunk_idx_u32}` with `High64Hash` co-location.
2. **Pages (v1):** Direct `4 KiB` aligned read/write views backed by `LogAddr` slots for zero-parse upper layers.
3. **Graphs (v1):** Vertex `u64` stored in `key.hi`, target/bucket in `key.lo`, collection set to `High64Hash`. Supports both **adjacency-run delta updates** (`AdjacencyMergeOperator` maintaining sorted `u64` neighbor runs + edge attributes with SIMD set union/difference during compaction) and range scans over `(vertex_id, 0) .. (vertex_id, UINT64_MAX)`.
4. **Documents (Phase 2):** Binary JSON / MsgPack payloads using `DocPatchMergeOperator` (RFC 7396 merge-patch / field delta) + projected field extraction into `Arena` tapes.

---

## 6. Dual Public Surface: C++23 Fiber API + C99 ABI

Both APIs operate over the **exact same Arrow-compatible SoA batch buffers** owned by a caller-reusable `Arena`:

* **C++23 Fiber-Native (`include/tinystore/tinystore.hpp`):**
  * `StoreShard` methods execute directly on the caller's `tinyio::IO&` with zero thread switching.
  * `Store` (multi-shard) splits batches by shard, posts sub-tasks via `IO::Post`, and suspends the calling fiber on a [`tinyio::Latch`](../../src/tinyio/runtime/fiber_sync.hpp) when invoked from inside a fiber.
* **C99 One-Struct-Per-Call ABI (`include/tinystore/tinystore.h`):**
  * Strict `-std=c99 -Wpedantic` header with flat operation structs (`tinystore_read_t`, `tinystore_write_t`, `tinystore_scan_t`, `tinystore_sample_t`, `tinystore_stage_t`, `tinystore_commit_t`).
  * Detects if called from an external non-`tinyio` thread, posts to the `Store`'s internal `IO` worker pool, and blocks on `std::atomic::wait` (plus optional C completion callback for async Rust/Python runtimes).

> [!CAUTION]
> Calling the blocking synchronous C99 entrypoint from *inside* an active `tinyio::IO` owner thread is rejected with `TINYIO_CHECK` to prevent starving the `io_uring` event loop; fiber callers use the C++23 fiber API (or the C99 async callback form).

---

## 7. Proposed Source Layout & Implementation Phases

```text
src/tinystore/
├── CMakeLists.txt              # tinyio::tinystore target (C++23 + C99 header install)
├── tinystore.hpp               # C++23 umbrella header (Store, StoreShard, Transaction, Arena)
├── tinystore.h                 # Pure C99 one-struct-per-call ABI
├── core/
│   ├── types.hpp               # Key128, CollectionId, SeqNo, Arena, TapeBatch
│   ├── uuid7.hpp               # Lock-free per-shard RFC 9562 UUIDv7 generator & time-range helpers
│   ├── block_io.{hpp,cc}       # 4 KiB Direct (Read/Write), Buffered, and SimDisk
│   ├── memtable.{hpp,cc}       # Single-threaded SIMD B-Tree (rightmost append fast path + rank counts)
│   ├── log_segment.{hpp,cc}    # Group-commit WAL + Blob Log + segment GC
│   ├── sstable.{hpp,cc}        # SoA 4 KiB blocks, Binary Fuse filter, SIMD fences
│   ├── block_cache.{hpp,cc}    # Per-shard MADV_HUGEPAGE SIEVE cache
│   └── compaction.{hpp,cc}     # Leveled compaction (disjoint UUIDv7 trivial moves + MergeOperator)
├── engine/
│   ├── shard.{hpp,cc}          # Lock-free single-IO StoreShard + recovery
│   ├── transaction.{hpp,cc}    # MVCC snapshots, OCC validation, Stage/Commit 2PC
│   └── coordinator.{hpp,cc}    # Multi-shard partitioning, fan-out, N-way scan merge
├── modalities/
│   ├── blob.hpp                # Chunked & inline blob helpers
│   ├── page.hpp                # 4 KiB page modality
│   └── graph.{hpp,cc}          # High64Hash graph codec + AdjacencyMergeOperator
└── c_api/
    └── tinystore_c.cc          # C99 struct-per-call implementation & futex bridge
```

### Build Order (Incremental & Verifiable)
1. **Milestone 1 — Foundation (`core/types`, `Arena`, `BlockIo`, `SimDisk`):** `Key128`, reusable `Arena`/Tape buffers, `Direct` + `Buffered` + `SimDisk` fault-injecting `4 KiB` backend, wired into `CMakeLists.txt` under `TINYIO_BUILD_STORE`.
2. **Milestone 2 — Single-Shard Memory & Durability (`MemTable`, `LogSegment`):** SIMD B-Tree MemTable (with rank sampling) + group-commit `4 KiB` Unified WAL/Blob Log + crash-replay tests on `SimDisk`.
3. **Milestone 3 — Immutable Storage Path (`SSTable`, `SIEVE`, `Compaction`, `MergeOperator`):** SoA `4 KiB` SST blocks, Binary Fuse filter, pinned SIMD fence pointers, `MADV_HUGEPAGE` SIEVE cache, leveled compaction, and Log Segment GC.
4. **Milestone 4 — Sharding & Transactions (`StoreShard`, `Coordinator`, `Stage`/`Commit`):** Multi-shard routing (`FullHash` / `High64Hash`), $N$-way parallel range-scan merge, Serializable OCC, and Primary-Shard 2PC recovery.
5. **Milestone 5 — Modalities & C99 ABI (`Graph`, `Page`, `tinystore.h`):** `AdjacencyMergeOperator`, C99 struct-per-call ABI (`-std=c99` test target), and YCSB/NVMe A/B benchmark harness (`make release`).
