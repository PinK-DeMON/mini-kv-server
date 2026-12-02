#include <gtest/gtest.h>
#include <chrono>
#include <future>
#include <thread>
#include <atomic>
#include <string>
#include <memory>
#include <cstdint>
#include <utility>

#include "blocking_queue.hpp"

using namespace std::chrono_literals;

TEST(BlockingQueueTest, InvalidCapacityThrows) {
    EXPECT_THROW(BlockingQueue<int>(0), std::invalid_argument);
}

TEST(BlockingQueueTest, BasicFifoAndDrainAfterClose) {
    BlockingQueue<int> q(20);
    EXPECT_TRUE(q.isEmpty());
    EXPECT_EQ(q.size(), 0);
    EXPECT_FALSE(q.isClosed());

    EXPECT_TRUE(q.push(1));
    EXPECT_TRUE(q.push(2));
    EXPECT_TRUE(q.push(3));
    EXPECT_EQ(q.size(), 3);
    EXPECT_FALSE(q.isEmpty());

    q.close();
    EXPECT_TRUE(q.isClosed());
    EXPECT_FALSE(q.push(4));
    EXPECT_EQ(q.size(), 3);

    EXPECT_EQ(q.pop(), 1);
    EXPECT_EQ(q.pop(), 2);
    EXPECT_EQ(q.pop(), 3);
    EXPECT_EQ(q.pop(), std::nullopt);
    EXPECT_TRUE(q.isEmpty());

    EXPECT_NO_THROW(q.close());
    EXPECT_TRUE(q.isClosed());
}

TEST(BlockingQueueTest, MoveOnlyAndEmplace) {
    BlockingQueue<std::unique_ptr<int>> ptrs(10);
    ptrs.push(std::make_unique<int>(42));
    auto ptr = ptrs.pop();
    ASSERT_TRUE(ptr.has_value());
    ASSERT_NE(*ptr, nullptr);
    EXPECT_EQ(**ptr, 42); // 两层解引用：先从 optional 解出 unique_ptr，再从 unique_ptr 解出 int 数值

    BlockingQueue<std::pair<int, std::string>> pq(10);
    pq.emplace(10, "hello!");
    auto item = pq.pop();
    ASSERT_TRUE(item.has_value());
    EXPECT_EQ(item->first, 10);
    EXPECT_EQ(item->second, "hello!");
}

TEST(BlockingQueueTest, PushBlocksWhenFullUntilPop) {
    BlockingQueue<int> q(2);
    std::atomic<bool> pushed{false};
    q.push(1);
    q.push(2);
    std::thread t([&] {
        q.push(3);
        pushed = true;
    });
    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(pushed.load());
    auto val = q.pop();
    EXPECT_EQ(val, 1);
    t.join();
    EXPECT_TRUE(pushed.load());  
    EXPECT_EQ(q.pop(), 2);
    EXPECT_EQ(q.pop(), 3);
}

TEST(BlockingQueueTest, PopBlocksWhenEmptyUntilPush) {
    BlockingQueue<int> q(2);
    std::atomic<bool> popped{false};

    std::packaged_task<std::optional<int>()> task([&] {
        auto result = q.pop();
        popped = true;
        return result;
    });
    std::future<std::optional<int>> fut = task.get_future();
    std::thread t(std::move(task));

    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(popped.load());
    q.push(1);
    t.join();
    std::optional<int> result = fut.get();
    EXPECT_TRUE(popped.load());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, 1);
}

TEST(BlockingQueueTest, CloseWakesAllBlockedWaiters) {
    // 1. 唤醒多个阻塞在 pop() 上的消费者
    BlockingQueue<int> q1(4);
    std::thread consumers[4];
    std::future<std::optional<int>> fut1[4];
    std::atomic<int> popped_count{0};

    for (int i = 0; i < 4; ++i) {
        std::packaged_task<std::optional<int>()> task([&] {
            auto result = q1.pop();
            ++popped_count;
            return result;
        });
        fut1[i] = task.get_future();
        consumers[i] = std::thread(std::move(task));
    }

    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(popped_count.load(), 0);

    q1.close();
    EXPECT_TRUE(q1.isClosed());

    for (auto& th : consumers) {
        th.join();
    }
    EXPECT_EQ(popped_count.load(), 4);
    for (int i = 0; i < 4; ++i) {
        std::optional<int> result = fut1[i].get();
        EXPECT_FALSE(result.has_value());
    }

    // 2. 唤醒多个阻塞在 push() 上的生产者
    BlockingQueue<int> q2(2);
    for (int i = 0; i < 2; ++i) {
        EXPECT_TRUE(q2.push(1));
    }

    std::thread producers[4];
    std::future<bool> fut2[4];
    std::atomic<int> pushed_count{0};

    for (int i = 0; i < 4; ++i) {
        std::packaged_task<bool()> task([&] {
            bool ok = q2.push(1);
            ++pushed_count;
            return ok;
        });
        fut2[i] = task.get_future();
        producers[i] = std::thread(std::move(task));
    }

    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(pushed_count.load(), 0);

    q2.close();
    EXPECT_TRUE(q2.isClosed());

    for (auto& th : producers) {
        th.join();
    }
    EXPECT_EQ(pushed_count.load(), 4);
    for (int i = 0; i < 4; ++i) {
        EXPECT_FALSE(fut2[i].get());
    }
    EXPECT_EQ(q2.size(), 2u);
}

TEST(BlockingQueueTest, MpmcConcurrencyIntegrity) {
    BlockingQueue<int> q(16);
    std::thread producer[4];
    std::thread consumer[4];
    std::atomic<int> count{0};
    std::atomic<int64_t> sum{0};

    for (int i = 0; i < 4; ++i) {
        producer[i] = std::thread([&, i] {
            for (int j = 1; j <= 25000; ++j) {
                q.push(i * 25000 + j);
            }
        });
    }

    for (int i = 0; i < 4; ++i) {
        consumer[i] = std::thread([&] {
            while (auto v = q.pop()) {          
                count++;
                sum += *v;
            }
        });
    }

    for (int i = 0; i < 4; ++i) {
        producer[i].join();
    }

    q.close();

    for (int i = 0; i < 4; ++i) {
        consumer[i].join();
    }

    EXPECT_EQ(count.load(), 100000);
    int64_t expect_sum = static_cast<int64_t>((1 + 100000)) * 50000;
    EXPECT_TRUE(q.isEmpty());
    EXPECT_EQ(sum.load(), expect_sum);
}

TEST(BlockingQueueTest, PackagedTaskDeliveryAndException) {
    BlockingQueue<std::packaged_task<int()>> task_queue(2);
    std::packaged_task<int()> task1([] {
        return 42;
    });
    std::packaged_task<int()> task2([] () -> int {
        throw std::runtime_error("ERROR: Test");
    });

    std::future<int> fut1 = task1.get_future();
    std::future<int> fut2 = task2.get_future();

    std::thread task_thread([&] {
        while (auto task = task_queue.pop()) {
            (*task)();
        }
    });

    task_queue.push(std::move(task1));
    task_queue.push(std::move(task2));
    task_queue.close();

    task_thread.join();
    EXPECT_EQ(fut1.get(), 42);
    EXPECT_THROW(fut2.get(), std::runtime_error);
}