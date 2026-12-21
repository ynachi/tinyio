#include "tinyio/runtime/buffer_pool.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <climits>
#include <concepts>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <set>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyio/error.hpp"
#include "tinyio/runtime/runtime.hpp"

using namespace tinyio;

static_assert(sizeof(FixedRegion) == 16);
static_assert(sizeof(ConstFixedRegion) == 16);

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TEST(FixedBufferPoolTest, ConstructorRejectsBadSlotGeometry) {
    // not a power of two
    EXPECT_THROW(FixedBufferPool(3000, 4), std::invalid_argument);
    // below one page
    EXPECT_THROW(FixedBufferPool(2048, 4), std::invalid_argument);
    // 2 GiB slots: cannot be sliced into 1 GiB registration chunks
    EXPECT_THROW(FixedBufferPool(size_t{1} << 31U, 4), std::invalid_argument);
    // no slots
    EXPECT_THROW(FixedBufferPool(4096, 0), std::invalid_argument);
}

TEST(FixedBufferPoolTest, GeometryIsTwoMiBAligned) {
    FixedBufferPool pool(4096, 8);
    std::vector<iovec> table;
    EXPECT_EQ(pool.AppendRegions(table), 0u);

    ASSERT_EQ(table.size(), 1u);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(table[0].iov_base) % FixedBufferPool::k_huge_page_size,
              0u);
    EXPECT_EQ(table[0].iov_len, 4096u * 8u);
    EXPECT_EQ(pool.SlotSize(), 4096u);
    EXPECT_EQ(pool.Capacity(), 8u);
    EXPECT_EQ(pool.Available(), 8u);
}

// ---------------------------------------------------------------------------
// Registration math
// ---------------------------------------------------------------------------

TEST(FixedBufferPoolTest, SlotMathTwoRegions) {
    // 1 MiB slots x 1537 = ~1.5 GiB of virtual address space. The mapping is
    // lazy and nothing is registered here, so no page is ever touched.
    FixedBufferPool pool(1 << 20, 1537);

    std::vector<iovec> table;
    const uint16_t base_idx = pool.AppendRegions(table);
    const size_t total_bytes = pool.SlotSize() * pool.Capacity();

    EXPECT_EQ(table.size(), 2u);
    EXPECT_EQ(base_idx, 0);
    EXPECT_EQ(table[0].iov_len, FixedBufferPool::k_one_gib);
    EXPECT_EQ(table[1].iov_len, total_bytes - FixedBufferPool::k_one_gib);

    // Branchless region math: region 0 holds slots [0, 1023], region 1 the
    // remaining 513. LIFO seeding pops slots 0..1536 in order.
    std::vector<FixedBuffer> leases;
    leases.reserve(1537);
    for (uint32_t i = 0; i < 1537; ++i) {
        auto buf = pool.Take();
        ASSERT_TRUE(buf.has_value());
        leases.push_back(std::move(*buf));
    }

    EXPECT_EQ(FixedRegion(leases[0]).buf_index, 0);
    EXPECT_EQ(FixedRegion(leases[1023]).buf_index, 0);
    EXPECT_EQ(FixedRegion(leases[1024]).buf_index, 1);
    EXPECT_EQ(FixedRegion(leases[1536]).buf_index, 1);
}

TEST(FixedBufferPoolTest, ThreeRegionAppendAndBoundaryIndexes) {
    // 64 KiB x 40960 slots = 2.5 GiB: three registration chunks of 1 GiB +
    // 1 GiB + 0.5 GiB. Pages are never touched (lazy mapping).
    FixedBufferPool pool(65536, 40960);

    std::vector<iovec> table{
        {nullptr, 1},
        {nullptr, 1},
    };  // two foreign entries
    const uint16_t first = pool.AppendRegions(table);
    const size_t total_bytes = pool.SlotSize() * pool.Capacity();

    EXPECT_EQ(first, 2u);
    ASSERT_EQ(table.size(), 5u);
    EXPECT_EQ(table[2].iov_len, FixedBufferPool::k_one_gib);
    EXPECT_EQ(table[3].iov_len, FixedBufferPool::k_one_gib);
    EXPECT_EQ(table[4].iov_len, total_bytes - 2 * FixedBufferPool::k_one_gib);

    // Chunk-boundary slots resolve to the right table index.
    std::vector<FixedBuffer> leases;
    leases.reserve(40960);
    for (uint32_t i = 0; i < 40960; ++i) {
        auto buf = pool.Take();
        ASSERT_TRUE(buf.has_value());
        leases.push_back(std::move(*buf));
    }

    EXPECT_EQ(FixedRegion(leases[0]).buf_index, 2u);
    EXPECT_EQ(FixedRegion(leases[16383]).buf_index, 2u);
    EXPECT_EQ(FixedRegion(leases[16384]).buf_index, 3u);
    EXPECT_EQ(FixedRegion(leases[32767]).buf_index, 3u);
    EXPECT_EQ(FixedRegion(leases[32768]).buf_index, 4u);
    EXPECT_EQ(FixedRegion(leases[40959]).buf_index, 4u);

    // No slot may straddle a 1 GiB registration boundary: the slot size
    // (64 KiB = 2^16) evenly divides 1 GiB (2^30), so every chunk boundary
    // falls exactly on a slot boundary.
    static_assert((FixedBufferPool::k_one_gib % 65536) == 0);
    for (const uint32_t ord : {0u, 16383u, 16384u, 32767u, 32768u, 40959u}) {
        const size_t off = size_t{ord} * 65536;
        EXPECT_EQ(off >> 30U, (off + 65535) >> 30U)
            << "slot " << ord << " straddles a chunk boundary";
    }
}

// ---------------------------------------------------------------------------
// Take / release
// ---------------------------------------------------------------------------

TEST(FixedBufferPoolTest, TakeReturnsValidBuffer) {
    FixedBufferPool pool(4096, 4);

    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());
    EXPECT_TRUE(static_cast<bool>(*buf));
    EXPECT_NE(buf->Span().data(), nullptr);
    EXPECT_EQ(buf->Span().size(), 4096u);
    EXPECT_EQ(pool.Available(), 3u);
}

TEST(FixedBufferPoolTest, LifoWarmthOrder) {
    FixedBufferPool pool(4096, 4);

    auto a = pool.Take();
    auto b = pool.Take();
    auto c = pool.Take();
    auto d = pool.Take();
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(c.has_value());
    ASSERT_TRUE(d.has_value());
    const std::byte* b_ptr = b->Span().data();
    const std::byte* d_ptr = d->Span().data();

    // Release b then d: the LIFO top is now d, then b (recently returned slots
    // are the hot ones).
    b->Release();
    d->Release();
    EXPECT_EQ(pool.Available(), 2u);

    auto e = pool.Take();
    auto f = pool.Take();
    ASSERT_TRUE(e.has_value());
    ASSERT_TRUE(f.has_value());
    EXPECT_EQ(e->Span().data(), d_ptr);
    EXPECT_EQ(f->Span().data(), b_ptr);
}

TEST(FixedBufferPoolTest, SlotsAreUniqueAndDense) {
    FixedBufferPool pool(4096, 8);
    std::vector<iovec> table;
    pool.AppendRegions(table);
    auto* base = static_cast<std::byte*>(table[0].iov_base);

    std::vector<FixedBuffer> leases;
    for (uint32_t i = 0; i < 8; ++i) {
        auto buf = pool.Take();
        ASSERT_TRUE(buf.has_value());
        leases.push_back(std::move(*buf));
    }

    std::set<std::byte*> ptrs;
    for (const auto& lease : leases) {
        EXPECT_TRUE(static_cast<bool>(lease));
        ptrs.insert(const_cast<std::byte*>(lease.Span().data()));
        const auto offset = static_cast<size_t>(lease.Span().data() - base);
        EXPECT_EQ(offset % pool.SlotSize(), 0u);
        EXPECT_LT(offset, pool.SlotSize() * pool.Capacity());
        EXPECT_EQ(lease.Span().size(), 4096u);
    }
    EXPECT_EQ(ptrs.size(), 8u);

    // Exhausted: the next non-blocking take fails with EAGAIN.
    auto extra = pool.Take();
    ASSERT_FALSE(extra.has_value());
    EXPECT_EQ(extra.error().Value(), EAGAIN);
    EXPECT_EQ(pool.Available(), 0u);
}

TEST(FixedBufferPoolTest, DestructorReleasesSlotBackToPool) {
    FixedBufferPool pool(4096, 4);
    EXPECT_EQ(pool.Available(), 4u);
    {
        auto buf = pool.Take();
        ASSERT_TRUE(buf.has_value());
        EXPECT_EQ(pool.Available(), 3u);
    }
    // buf destroyed here -- the slot must be back.
    EXPECT_EQ(pool.Available(), 4u);
}

TEST(FixedBufferPoolTest, ExplicitReleaseIsIdempotent) {
    FixedBufferPool pool(4096, 4);

    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());

    buf->Release();
    EXPECT_FALSE(static_cast<bool>(*buf));
    EXPECT_EQ(pool.Available(), 4u);

    // A second release must be a no-op -- no double return to the pool.
    buf->Release();
    EXPECT_EQ(pool.Available(), 4u);
}

// ---------------------------------------------------------------------------
// Move semantics
// ---------------------------------------------------------------------------

TEST(FixedBufferPoolTest, MoveConstructorTransfersOwnership) {
    FixedBufferPool pool(4096, 4);

    auto src = pool.Take();
    ASSERT_TRUE(src.has_value());
    EXPECT_EQ(pool.Available(), 3u);

    FixedBuffer dst = std::move(*src);

    EXPECT_TRUE(static_cast<bool>(dst));
    EXPECT_FALSE(static_cast<bool>(*src));
    // Still one slot outstanding -- the move did not release it.
    EXPECT_EQ(pool.Available(), 3u);
}

TEST(FixedBufferPoolTest, MoveAssignmentReleasesExistingBuffer) {
    FixedBufferPool pool(4096, 4);

    auto buf1 = pool.Take();
    auto buf2 = pool.Take();
    ASSERT_TRUE(buf1.has_value());
    ASSERT_TRUE(buf2.has_value());
    EXPECT_EQ(pool.Available(), 2u);

    // Assign buf2 into buf1: buf1's old slot must be released before taking
    // buf2's.
    *buf1 = std::move(*buf2);

    EXPECT_TRUE(static_cast<bool>(*buf1));
    EXPECT_FALSE(static_cast<bool>(*buf2));
    // One slot was released (old buf1), one is still held (now in buf1).
    EXPECT_EQ(pool.Available(), 3u);
}

TEST(FixedBufferPoolTest, SelfMoveAssignmentIsNoOp) {
    FixedBufferPool pool(4096, 4);

    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());

    auto* raw = &*buf;
#if defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Wself-move"
#else
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wself-move"
#endif
    *raw = std::move(*raw);
#if defined(__clang__)
#    pragma clang diagnostic pop
#else
#    pragma GCC diagnostic pop
#endif

    // The buffer must still be valid after the self-move.
    EXPECT_TRUE(static_cast<bool>(*buf));
    EXPECT_EQ(pool.Available(), 3u);
}

// ---------------------------------------------------------------------------
// IO::RegisterBuffers
// ---------------------------------------------------------------------------

TEST(FixedBufferPoolRuntimeTest, RegisterBuffersValidation) {
    FixedBufferPool pool(4096, 2);
    IO io{0, IoOptions{}};

    // Empty region list is rejected.
    auto empty_res = io.RegisterBuffers({});
    ASSERT_FALSE(empty_res.has_value());
    EXPECT_EQ(empty_res.error().Value(), EINVAL);

    // Too many regions (> IOV_MAX) is rejected.
    std::vector<iovec> too_many(static_cast<size_t>(IOV_MAX) + 1);
    auto over_res = io.RegisterBuffers(too_many);
    ASSERT_FALSE(over_res.has_value());
    EXPECT_EQ(over_res.error().Value(), EINVAL);

    // Registering once succeeds; a second call returns EBUSY.
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    ASSERT_TRUE(io.RegisterBuffers(iovs).has_value());
    auto second_res = io.RegisterBuffers(iovs);
    ASSERT_FALSE(second_res.has_value());
    EXPECT_EQ(second_res.error().Value(), EBUSY);
}

TEST(FixedBufferPoolRuntimeTest, RegisterBuffersAfterActivateReturnsEbusy) {
    FixedBufferPool pool(4096, 1);
    IO io{0, IoOptions{}};
    std::stop_source ss;
    (void)ss.request_stop();
    io.Run(ss.get_token());

    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    auto res = io.RegisterBuffers(iovs);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().Value(), EBUSY);
}

TEST(FixedBufferPoolRuntimeTest, MultiplePoolsShareOneRegistrationTable) {
    FixedBufferPool small_pool(4096, 2);
    FixedBufferPool large_pool(65536, 4);
    IO io{0, IoOptions{}};

    std::vector<iovec> iovs;
    EXPECT_EQ(small_pool.AppendRegions(iovs), 0u);
    EXPECT_EQ(large_pool.AppendRegions(iovs), 1u);
    ASSERT_EQ(iovs.size(), 2u);
    ASSERT_TRUE(io.RegisterBuffers(iovs).has_value());

    auto small = small_pool.Take();
    auto large = large_pool.Take();
    ASSERT_TRUE(small.has_value());
    ASSERT_TRUE(large.has_value());
    EXPECT_EQ(FixedRegion(*small).buf_index, 0u);
    EXPECT_EQ(FixedRegion(*large).buf_index, 1u);
}

// ---------------------------------------------------------------------------
// FixedRegion: a sub-slice of a leased slot
// ---------------------------------------------------------------------------

TEST(FixedRegionTest, SliceStaysInsideTheSlot) {
    FixedBufferPool pool(65536, 2);
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);

    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());

    auto region = buf->Slice(4096, 8192);
    EXPECT_EQ(region.size, 8192u);
    EXPECT_EQ(region.data, buf->Span().data() + 4096);
    EXPECT_EQ(region.buf_index, FixedRegion(*buf).buf_index);
    EXPECT_EQ(region.Span().size(), 8192u);
}

TEST(FixedRegionTest, WholeSlotConvertsToARegion) {
    FixedBufferPool pool(4096, 2);
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);

    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());

    FixedRegion region = *buf;
    EXPECT_EQ(region.size, 4096u);
    EXPECT_EQ(region.data, buf->Span().data());
    EXPECT_EQ(region.buf_index, 0u);
}

// An empty lease has nothing to slice: converting it aborts rather than
// handing the kernel a region with no address.
TEST(FixedRegionDeathTest, EmptyLeaseConversionTerminates) {
    FixedBuffer empty;

    EXPECT_DEATH(
        {
            const FixedRegion region = empty;
            (void)region;
        },
        "empty lease");
}

TEST(FixedRegionDeathTest, SliceOutsideTheSlotTerminates) {
    FixedBufferPool pool(4096, 2);
    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());

    EXPECT_DEATH((void)buf->Slice(4096, 1), "outside slot");
}

TEST(FixedRegionDeathTest, EmptySliceTerminates) {
    FixedBufferPool pool(4096, 2);
    auto buf = pool.Take();
    ASSERT_TRUE(buf.has_value());

    EXPECT_DEATH((void)buf->Slice(0, 0), "outside slot");
}

template <typename T>
concept CanRead =
    requires(IO& rt, const UniqueFd& fd, T&& buf) { rt.Read(fd, std::forward<T>(buf)); };
template <typename T>
concept CanWrite =
    requires(IO& rt, const UniqueFd& fd, T&& buf) { rt.Write(fd, std::forward<T>(buf)); };

static_assert(CanRead<FixedBuffer&>);
static_assert(CanRead<FixedRegion>);
static_assert(!CanRead<const FixedBuffer&>);
static_assert(!CanRead<ConstFixedRegion>);
static_assert(!CanRead<std::span<std::byte>>);

static_assert(CanWrite<FixedBuffer&>);
static_assert(CanWrite<const FixedBuffer&>);
static_assert(CanWrite<FixedRegion>);
static_assert(CanWrite<ConstFixedRegion>);
static_assert(!CanWrite<std::span<const std::byte>>);

// A region writes and reads back through the ring, at a file offset that is
// not the start of the slot.
TEST(FixedRegionTest, RegionWriteAndReadBack) {
    FixedBufferPool pool(4096, 2);
    IO io{0, IoOptions{}};
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    ASSERT_TRUE(io.RegisterBuffers(iovs).has_value());

    std::stop_source ss;
    (void)io.Spawn([&pool, &ss](IO& fio) noexcept {
        const auto path = std::filesystem::temp_directory_path() / "tinyio_region_test.bin";

        auto fd_res = fio.Open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        auto buf = pool.Take();
        ASSERT_TRUE(buf.has_value());
        std::memset(buf->Span().data(), 'R', buf->Span().size());

        // Write the first half of the slot at file offset 0 (testing unified
        // trailing args: file_offset, rw_flags).
        auto written = fio.Write(fd, buf->Slice(0, 2048), 0, 0);
        ASSERT_TRUE(written.has_value());
        EXPECT_EQ(*written, 2048u);

        // Read it back directly into a prvalue slice of the second half.
        auto reader = pool.Take();
        ASSERT_TRUE(reader.has_value());
        auto read = fio.Read(fd, reader->Slice(2048, 2048), 0);
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(*read, 2048u);
        EXPECT_EQ(std::memcmp(reader->Span().data() + 2048, "RRRR", 4), 0);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(path.c_str());
        (void)ss.request_stop();
    });
    io.Run(ss.get_token());
}

TEST(FixedRegionTest, ConstFixedBufferSlicingAndWrite) {
    FixedBufferPool pool(4096, 1);
    IO io{0, IoOptions{}};
    std::vector<iovec> iovs;
    pool.AppendRegions(iovs);
    ASSERT_TRUE(io.RegisterBuffers(iovs).has_value());

    std::stop_source ss;
    (void)io.Spawn([&pool, &ss](IO& fio) noexcept {
        const auto path = std::filesystem::temp_directory_path() / "tinyio_const_region_test.bin";
        auto fd_res = fio.Open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
        ASSERT_TRUE(fd_res.has_value());
        UniqueFd fd = std::move(*fd_res);

        auto buf = pool.Take();
        ASSERT_TRUE(buf.has_value());
        std::memset(buf->Span().data(), 'C', buf->Span().size());

        const FixedBuffer& cbuf = *buf;
        static_assert(std::is_same_v<decltype(cbuf.Span()), std::span<const std::byte>>);
        static_assert(std::is_same_v<decltype(cbuf.Slice(0, 1024)), ConstFixedRegion>);
        EXPECT_EQ(cbuf.Span().first(4).size(), 4u);
        EXPECT_EQ(cbuf.Span().subspan(4, 8).size(), 8u);

        auto w1 = fio.Write(fd, cbuf.Slice(0, 1024), 0);
        ASSERT_TRUE(w1.has_value());
        EXPECT_EQ(*w1, 1024u);

        auto w2 = fio.Write(fd, cbuf, 1024);
        ASSERT_TRUE(w2.has_value());
        EXPECT_EQ(*w2, 4096u);

        (void)fio.Close(std::move(fd));
        (void)fio.Remove(path.c_str());
        (void)ss.request_stop();
    });
    io.Run(ss.get_token());
}
