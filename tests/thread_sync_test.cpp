#include <thread>
#include <mutex>
#include <shared_mutex>
#include <gtest/gtest.h>

using namespace std::chrono_literals;

TEST(syncTest, MutexProtectsCounter) {
    int counter = 0;
    std::mutex mtx;
    std::thread t[5];
    for (int i = 0; i < 5; ++i) {
        t[i] = std::thread([&] {
            for (int j = 0; j < 100000; ++j) {
                std::lock_guard<std::mutex> grd(mtx);
                counter++;
            }
        });
    }
    for (int i = 0; i < 5; ++i) t[i].join();
    EXPECT_EQ(counter, 500000);
}

TEST(syncTest, AvoidDeadLock) {
    std::mutex mtx1;
    std::mutex mtx2;
    int counter1 = 0;
    int counter2 = 0;
    std::thread t[6];
    for (int i = 0; i < 6; ++i) {
        t[i] = std::thread([&, i] {
            for (int j = 0; j < 10000; ++j) {
                if (i % 2 == 0) {
                    std::scoped_lock grd(mtx1, mtx2);
                    counter1 += 1;
                    counter2 += 2;
                } else {
                    std::scoped_lock grd(mtx2, mtx1);
                    counter1 += 1;
                    counter2 += 2;
                }
            }
        });
    }
    for (int i = 0; i < 6; ++i) t[i].join();
    EXPECT_EQ(counter1, 60000);
    EXPECT_EQ(counter2, 120000);
}

TEST(syncTest, ReadAndWriteSync) {
    int count1 = 0;
    int count2 = 0;
    std::thread reader[10];
    std::thread writer;

    std::shared_mutex mtx;
    writer = std::thread([&] {
    for (int i = 0; i < 1000; ++i) {
        std::unique_lock grd(mtx);
        count1++;
        count2++;
    }
});
    for (int i = 0; i < 10; ++i) {
        reader[i] = std::thread([&] {
            for (int j = 0; j < 1000; ++j) {
                std::shared_lock grd(mtx);
                EXPECT_EQ(count1, count2);
            }
        });
    }
    writer.join();
    for (int i = 0; i < 10; ++i) reader[i].join();
}