#include <gtest/gtest.h>
#include <vector>

TEST(HelloTest, BasicAssertions) {
    EXPECT_EQ(1 + 1, 2);
}

TEST(HelloTest, IntentionalOutOfBounds) {
    std::vector<int> v = {1, 2, 3};
    // v[3] = 42; // 故意越界写！合法下标只有 0, 1, 2
    EXPECT_EQ(v[0], 1);
}