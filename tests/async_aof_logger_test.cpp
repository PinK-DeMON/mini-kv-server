#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "async_aof_logger.hpp"

namespace {

namespace fs = std::filesystem;

class AsyncAofLoggerTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        file_path_ = (fs::temp_directory_path() /
                      ("mini_kv_aof_" + std::string(info->name()) + ".aof"))
                         .string();
        fs::remove(file_path_);
    }

    void TearDown() override { fs::remove(file_path_); }

    std::string file_path_;
};

// 1. 构造参数校验、空文件恢复、空载荷忽略与幂等停机
TEST_F(AsyncAofLoggerTest, EmptyFileInvalidArgsAndIdempotentStop) {
    EXPECT_THROW(AsyncAofLogger(file_path_, FsyncPolicy::kEverySec, 0), std::invalid_argument);

    AsyncAofLogger logger(file_path_, FsyncPolicy::kEverySec, 4096, std::chrono::milliseconds(50));
    std::vector<std::string> records;
    EXPECT_EQ(logger.recover([&](std::string_view sv) { records.emplace_back(sv); }), 0u);
    EXPECT_TRUE(records.empty());

    logger.append("");  // 空载荷忽略
    logger.stop();
    logger.stop();      // 幂等停机
    logger.append("after_stop_ignored");

    AsyncAofLogger reader(file_path_, FsyncPolicy::kAlways);
    EXPECT_EQ(reader.recover([&](std::string_view sv) { records.emplace_back(sv); }), 0u);
}

// 2. 二进制安全（含 \r\n 与 \0）、超阈值单条大记录、析构刷空与恢复一致
TEST_F(AsyncAofLoggerTest, BinarySafeLargeRecordAndDestructorDrain) {
    std::string binary_payload("SET\r\nk1\0v1\r\n\x01\x02\x7f", 16);
    std::string oversized_payload(10000, 'X');  // 超过 flush_threshold (1024B)

    {
        AsyncAofLogger logger(file_path_, FsyncPolicy::kEverySec, 1024, std::chrono::milliseconds(50));
        logger.append("normal_cmd");
        logger.append(binary_payload);
        logger.append(oversized_payload);
    }  // 析构自动刷空

    std::vector<std::string> recovered;
    AsyncAofLogger reader(file_path_, FsyncPolicy::kAlways);
    ASSERT_EQ(reader.recover([&](std::string_view sv) { recovered.emplace_back(sv); }), 3u);
    EXPECT_EQ(recovered[0], "normal_cmd");
    EXPECT_EQ(recovered[1], binary_payload);
    EXPECT_EQ(recovered[2], oversized_payload);
}

// 3. 三种 FsyncPolicy（kAlways / kEverySec / kNo）统一持久恢复验证
TEST_F(AsyncAofLoggerTest, AllFsyncPoliciesPersistCorrectly) {
    const std::vector<FsyncPolicy> policies = {
        FsyncPolicy::kAlways, FsyncPolicy::kEverySec, FsyncPolicy::kNo};

    for (std::size_t p = 0; p < policies.size(); ++p) {
        const std::string path = file_path_ + "_" + std::to_string(p);
        fs::remove(path);

        {
            AsyncAofLogger logger(path, policies[p], 256, std::chrono::milliseconds(20));
            for (int i = 0; i < 30; ++i) {
                logger.append("cmd_" + std::to_string(i));
            }
        }

        std::vector<std::string> recovered;
        AsyncAofLogger reader(path, FsyncPolicy::kAlways);
        ASSERT_EQ(reader.recover([&](std::string_view sv) { recovered.emplace_back(sv); }), 30u);
        EXPECT_EQ(recovered.front(), "cmd_0");
        EXPECT_EQ(recovered.back(), "cmd_29");
        fs::remove(path);
    }
}

// 4. 截断尾部容错（不完整长度头 / 残缺载荷 / 畸形超大长度防 OOM）与截断后继续追加
TEST_F(AsyncAofLoggerTest, TruncatedTailRecoveryAndRepair) {
    {
        AsyncAofLogger logger(file_path_, FsyncPolicy::kAlways);
        logger.append("valid_1");
        logger.append("valid_2");
    }
    const auto valid_size = fs::file_size(file_path_);

    // 场景 A：末尾追加 2 字节残缺长度头
    {
        std::ofstream ofs(file_path_, std::ios::binary | std::ios::app);
        ofs.write("\x05\x00", 2);
    }
    {
        std::vector<std::string> recovered;
        AsyncAofLogger logger(file_path_, FsyncPolicy::kAlways);
        EXPECT_EQ(logger.recover([&](std::string_view sv) { recovered.emplace_back(sv); }), 2u);
        EXPECT_EQ(fs::file_size(file_path_), valid_size);
    }

    // 场景 B：末尾追加声明长度为 0xFFFFFFFF 的损坏头 + 3 字节残缺载荷（验证不 OOM 且截断）
    {
        std::ofstream ofs(file_path_, std::ios::binary | std::ios::app);
        const std::uint32_t bad_len = 0xFFFFFFFFu;
        char hdr[4];
        std::memcpy(hdr, &bad_len, sizeof(bad_len));
        ofs.write(hdr, 4);
        ofs.write("abc", 3);
    }
    {
        std::vector<std::string> recovered;
        AsyncAofLogger logger(file_path_, FsyncPolicy::kAlways);
        ASSERT_EQ(logger.recover([&](std::string_view sv) { recovered.emplace_back(sv); }), 2u);
        EXPECT_EQ(recovered[0], "valid_1");
        EXPECT_EQ(recovered[1], "valid_2");
        EXPECT_EQ(fs::file_size(file_path_), valid_size);

        // 截断修复后继续追加应完全正常
        logger.append("valid_3");
    }

    std::vector<std::string> final_records;
    AsyncAofLogger checker(file_path_, FsyncPolicy::kAlways);
    ASSERT_EQ(checker.recover([&](std::string_view sv) { final_records.emplace_back(sv); }), 3u);
    EXPECT_EQ(final_records[2], "valid_3");
}

// 5. 重启二次打开保持 O_APPEND，不清空历史记录
TEST_F(AsyncAofLoggerTest, ReopenAppendsWithoutTruncatingHistory) {
    {
        AsyncAofLogger logger(file_path_, FsyncPolicy::kAlways);
        logger.append("session_1");
    }
    {
        AsyncAofLogger logger(file_path_, FsyncPolicy::kEverySec, 1024, std::chrono::milliseconds(20));
        logger.append("session_2");
    }

    std::vector<std::string> recovered;
    AsyncAofLogger reader(file_path_, FsyncPolicy::kAlways);
    ASSERT_EQ(reader.recover([&](std::string_view sv) { recovered.emplace_back(sv); }), 2u);
    EXPECT_EQ(recovered[0], "session_1");
    EXPECT_EQ(recovered[1], "session_2");
}

// 6. 多线程并发 append 完整性验证（适配 debug-asan & debug-tsan）
TEST_F(AsyncAofLoggerTest, ConcurrentMultiThreadAppend) {
    constexpr int kThreads = 4;
    constexpr int kPerThread = 2000;

    {
        AsyncAofLogger logger(file_path_, FsyncPolicy::kEverySec, 4096, std::chrono::milliseconds(30));
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t]() {
                for (int i = 0; i < kPerThread; ++i) {
                    logger.append("t" + std::to_string(t) + "_i" + std::to_string(i));
                }
            });
        }
        for (auto& th : workers) {
            th.join();
        }
    }

    std::set<std::string> unique_records;
    std::size_t total = 0;
    AsyncAofLogger reader(file_path_, FsyncPolicy::kAlways);
    const std::size_t count = reader.recover([&](std::string_view sv) {
        ++total;
        unique_records.emplace(sv);
    });

    EXPECT_EQ(count, static_cast<std::size_t>(kThreads * kPerThread));
    EXPECT_EQ(total, static_cast<std::size_t>(kThreads * kPerThread));
    EXPECT_EQ(unique_records.size(), static_cast<std::size_t>(kThreads * kPerThread));
}

}  // namespace