#include "tinyio-next/net.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <system_error>
#include <utility>

#include <gtest/gtest.h>

using namespace tinyio::next;

TEST(NetTest, UniqueFdMoveAndRelease) {
    std::array<int, 2> p{-1, -1};
    ASSERT_EQ(::pipe2(p.data(), O_CLOEXEC), 0);

    UniqueFd a{p[0]};
    UniqueFd b{p[1]};
    a = std::move(b);  // closes p[0], takes p[1]
    EXPECT_FALSE(b.Valid());
    EXPECT_EQ(::fcntl(p[0], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);

    const int raw = a.Release();
    EXPECT_FALSE(a.Valid());
    EXPECT_GE(::fcntl(raw, F_GETFD), 0);
    ::close(raw);
}

TEST(NetTest, SocketAddressParseAndRejectInvalid) {
    auto v4 = SocketAddress::Parse(8080, "127.0.0.1");
    auto v6 = SocketAddress::Parse(9090, "::1");
    auto any = SocketAddress::Parse(8080);
    ASSERT_TRUE(v4 && v6 && any);
    EXPECT_EQ(v4->Ip(), "127.0.0.1");
    EXPECT_EQ(v4->Port(), 8080);
    EXPECT_EQ(v6->Ip(), "::1");
    EXPECT_EQ(v6->Port(), 9090);
    EXPECT_EQ(any->Ip(), "0.0.0.0");

    // Malformed strings fail instead of degrading into 0.0.0.0 / ::.
    EXPECT_EQ(SocketAddress::V4(80, "not-an-ip").error(), std::errc::invalid_argument);
    EXPECT_EQ(SocketAddress::V6(80, "127.0.0.1").error(), std::errc::invalid_argument);
}

TEST(NetTest, TcpListenKeepsSocketBlocking) {
    auto listener = TcpListen(*SocketAddress::V4(0, "127.0.0.1"));
    ASSERT_TRUE(listener.has_value());

    const int flags = ::fcntl(listener->Get(), F_GETFL, 0);
    ASSERT_GE(flags, 0);
    EXPECT_EQ(flags & O_NONBLOCK, 0);

    // Exclusive port by default: a second listener on the same port fails with EADDRINUSE.
    SocketAddress bound;
    bound.len = sizeof(bound.raw);
    ASSERT_EQ(::getsockname(listener->Get(), bound.MutableData(), &bound.len), 0);
    EXPECT_EQ(TcpListen(bound).error(), std::errc::address_in_use);
}
