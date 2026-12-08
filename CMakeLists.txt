cmake_minimum_required(VERSION 3.16)
project(mini_kv_server LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)


include(FetchContent)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
)
FetchContent_MakeAvailable(googletest)

enable_testing()

find_package(Threads REQUIRED)
include(GoogleTest)
include_directories(include)

# --- Unit Test: AsyncAofLogger ---
add_executable(async_aof_logger_test
    tests/async_aof_logger_test.cpp
)
target_include_directories(async_aof_logger_test PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(async_aof_logger_test PRIVATE GTest::gtest_main Threads::Threads)
gtest_discover_tests(async_aof_logger_test)

# --- Benchmark: AsyncAofLogger ---
add_executable(async_aof_logger_bench
    bench/async_aof_logger_bench/async_aof_logger_bench.cpp
)
target_include_directories(async_aof_logger_bench PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(async_aof_logger_bench PRIVATE Threads::Threads)