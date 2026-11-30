#include <gtest/gtest.h>
#include <string>
#include <vector>
#include <utility>      // std::move

#include "KvEntry.hpp"

TEST(KVEntryTest, CopyAndMoveConstruction) {
    std::string k = "ABC";
    std::string v = "XYZ";
    KVEntry entry1(k, v); // 仅赋值，不拷贝、不移动
    KVEntry<>::reset_counts();
    ASSERT_EQ(KVEntry<>::copy_count, 0);
    ASSERT_EQ(KVEntry<>::move_count, 0);

    // 测试拷贝构造
    KVEntry entry2(entry1);
    EXPECT_EQ(KVEntry<>::copy_count, 1);
    EXPECT_EQ(KVEntry<>::move_count, 0);
    EXPECT_TRUE(entry2.equal(entry1));

    // 测试移动构造
    KVEntry entry3(std::move(entry1));
    EXPECT_EQ(KVEntry<>::copy_count, 1);
    EXPECT_EQ(KVEntry<>::move_count, 1);
    EXPECT_TRUE(entry3.equal(k, v));
    EXPECT_TRUE(entry1.isEmpty());
}

TEST(KVEntryTest, MoveAssignment) {
    KVEntry<>::reset_counts();

    std::string k = "ABC";
    std::string v = "XYZ";
    KVEntry entry1(k, v);
    KVEntry entry2(v, k);
    ASSERT_EQ(KVEntry<>::copy_count, 0);
    ASSERT_EQ(KVEntry<>::move_count, 0);

    // 测试移动赋值
    entry2 = std::move(entry1);
    EXPECT_EQ(KVEntry<>::copy_count, 0);
    EXPECT_EQ(KVEntry<>::move_count, 1);
    EXPECT_TRUE(entry2.equal(k, v));
    EXPECT_TRUE(entry1.isEmpty());

    // 测试自移动
    KVEntry<>& alias = entry2;
    entry2 = std::move(alias);
    EXPECT_TRUE(entry2.equal(k, v));
}

TEST(KVEntryTest, VectorReallocationWithNoexceptMoves) {
    KVEntry<true>::reset_counts();

    std::string k = "ABC";
    std::string v = "XYZ";
    ASSERT_EQ(KVEntry<true>::copy_count, 0);
    ASSERT_EQ(KVEntry<true>::move_count, 0);

    std::vector<KVEntry<true>> entries(5);
    for (int i = 0; i < 50; i++) entries.emplace_back(k, v);

    // 发生扩容后，旧元素全部通过移动构造进入新内存区域，因此拷贝构造次数为 0
    EXPECT_EQ(KVEntry<true>::copy_count, 0);
    EXPECT_NE(KVEntry<true>::move_count, 0);
}

TEST(KVEntryTest, VectorReallocationWithoutNoexceptCopies) {
    KVEntry<false>::reset_counts();

    std::string k = "ABC";
    std::string v = "XYZ";
    ASSERT_EQ(KVEntry<false>::copy_count, 0);
    ASSERT_EQ(KVEntry<false>::move_count, 0);

    std::vector<KVEntry<false>> entries(5);
    for (int i = 0; i < 50; i++) entries.emplace_back(k, v);

    // 由于没有 noexcept 保证，扩容时只能选择调用拷贝构造函数，因此移动构造次数为 0
    EXPECT_NE(KVEntry<false>::copy_count, 0);
    EXPECT_EQ(KVEntry<false>::move_count, 0);
}

TEST(KVEntryTest, MoveConstObjectFallsBackToCopy) {
    KVEntry<>::reset_counts();
    const KVEntry ce("A", "B");
    ASSERT_EQ(KVEntry<>::copy_count, 0);
    ASSERT_EQ(KVEntry<>::move_count, 0);

    // 测试对 const 对象调用移动构造会退化成拷贝构造
    KVEntry entry2 = std::move(ce);
    EXPECT_TRUE(entry2.equal("A", "B"));
    EXPECT_TRUE(ce.equal("A", "B"));
    EXPECT_EQ(KVEntry<>::copy_count, 1);
    EXPECT_EQ(KVEntry<>::move_count, 0);
}