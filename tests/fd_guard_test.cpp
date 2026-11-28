#include <cerrno>
#include <fcntl.h>      // ::fcntl, F_GETFD
#include <gtest/gtest.h>
#include <type_traits>  // std::is_copy_constructible_v
#include <unistd.h>     // ::pipe, ::close
#include <utility>      // std::move

#include "fd_guard.hpp"

// 辅助函数：检查一个 fd 当前在内核里是不是“打开”状态
static bool is_fd_open(int fd) {
    // F_GETFD 获取文件描述符标志：成功返回 >= 0；如果已被关闭，返回 -1 且 errno == EBADF
    return ::fcntl(fd, F_GETFD) != -1 || errno != EBADF;
}

// 用例 1：离开作用域时自动关闭 fd
TEST(FdGuardTest, AutoClosesOnScopeExit) {
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0); // 用 ASSERT_EQ：如果 pipe 失败，下面继续测没意义

    int read_fd = fds[0];
    int write_fd = fds[1];

    {
        FdGuard r(read_fd);
        FdGuard w(write_fd);

        EXPECT_TRUE(r.valid());
        EXPECT_TRUE(static_cast<bool>(r));
        EXPECT_EQ(r.get(), read_fd);
        EXPECT_TRUE(is_fd_open(read_fd));
        EXPECT_TRUE(is_fd_open(write_fd));
    } // 离开这里时，r 和 w 自动析构！

    // 验证两个 fd 真的已经被关掉了！
    EXPECT_FALSE(is_fd_open(read_fd));
    EXPECT_FALSE(is_fd_open(write_fd));
}

// 用例 2：编译期验证禁止拷贝
TEST(FdGuardTest, NonCopyable) {
    static_assert(!std::is_copy_constructible_v<FdGuard>);
    static_assert(!std::is_copy_assignable_v<FdGuard>);
    static_assert(std::is_move_constructible_v<FdGuard>);
    static_assert(std::is_move_assignable_v<FdGuard>);
}

// 用例 3：验证移动构造，改变从属关系
TEST(FdGuardTest, MoveConstructorTransferOwnership) {
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);

    int read_fd = fds[0];

    {
        FdGuard g1(read_fd);
        FdGuard g2(std::move(g1));
        EXPECT_FALSE(g1.valid());
        EXPECT_EQ(g1.get(), -1);
        EXPECT_EQ(g2.get(), read_fd);
        EXPECT_TRUE(is_fd_open(read_fd));
    }

    EXPECT_FALSE(is_fd_open(read_fd));
}
// 用例 4：验证移动赋值
TEST(FdGuardTest, MoveAssignmentClosesOldFd) {
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);

    int read_fd = fds[0];
    int write_fd = fds[1];

    {
        FdGuard g1(read_fd);
        FdGuard g2(write_fd);
        g1 = std::move(g2);
        EXPECT_FALSE(is_fd_open(read_fd));
        EXPECT_FALSE(g2.valid());
        EXPECT_EQ(g2.get(), -1);
        EXPECT_EQ(g1.get(), write_fd);
        EXPECT_TRUE(is_fd_open(write_fd));
    }

    EXPECT_FALSE(is_fd_open(write_fd));
}
// 用例 5：验证 reset & release
TEST(FdGuardTest, ResetAndRelease) {
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);

    int read_fd = fds[0];
    int write_fd = fds[1];

    int raw = -1;
    {
        FdGuard g1(read_fd);
        FdGuard g2(write_fd);

        g1.reset();
        EXPECT_FALSE(is_fd_open(read_fd));
        EXPECT_FALSE(g1.valid());

        raw = g2.release();
        EXPECT_EQ(raw, write_fd);
        EXPECT_TRUE(is_fd_open(write_fd));
        EXPECT_EQ(g2.get(), -1);
        EXPECT_FALSE(g2.valid());

        g1.reset(raw);
        EXPECT_TRUE(g1.valid());
        EXPECT_EQ(g1.get(), raw);

        g1.reset(g1.get());
        EXPECT_TRUE(g1.valid());
    }
    // 此时的 raw 指代的文件被对象 g1 析构时一同关闭
    EXPECT_FALSE(is_fd_open(raw));
}