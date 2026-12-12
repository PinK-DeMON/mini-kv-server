cmake_minimum_required(VERSION 3.16)
project(mini_kv_server LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 关闭不使用的 GoogleMock，加速首次配置与 CI 构建
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)

include(FetchContent)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
)
FetchContent_MakeAvailable(googletest)

enable_testing()
find_package(Threads REQUIRED)
include(GoogleTest)

# 1. 主服务可执行程序（Day 15 起联调 redis-cli）
add_executable(mini_kv_server src/main.cpp)
target_include_directories(mini_kv_server PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(mini_kv_server PRIVATE Threads::Threads)
target_compile_options(mini_kv_server PRIVATE -Wall -Wextra)

# 2. 统一注册 GoogleTest 单元测试的辅助函数（CI 自动全量回归）
function(add_kv_test target_name source_file)
    add_executable(${target_name} ${source_file})
    target_include_directories(${target_name} PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(${target_name} PRIVATE GTest::gtest_main Threads::Threads)
    target_compile_options(${target_name} PRIVATE -Wall -Wextra)
    gtest_discover_tests(${target_name})
endfunction()

# 按你仓库 tests/ 目录下实际存在的文件逐行列出（不存在的先注释掉）
add_kv_test(fd_guard_test           tests/fd_guard_test.cpp)
add_kv_test(lru_cache_test          tests/lru_cache_test.cpp)
add_kv_test(sharded_lru_cache_test  tests/sharded_lru_cache_test.cpp)
add_kv_test(async_aof_logger_test   tests/async_aof_logger_test.cpp)
add_kv_test(resp_parser_test        tests/resp_parser_test.cpp)
add_kv_test(command_dispatcher_test tests/command_dispatcher_test.cpp)

# 3. 性能基准目标（普通可执行文件，不调 gtest_discover_tests）
add_executable(dispatcher_alloc_bench bench/dispatcher_alloc_bench/dispatcher_alloc_bench.cpp)
target_include_directories(dispatcher_alloc_bench PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(dispatcher_alloc_bench PRIVATE Threads::Threads)
target_compile_options(dispatcher_alloc_bench PRIVATE -Wall -Wextra)

add_executable(buffer_bench bench/buffer_bench/buffer_bench.cpp)
target_include_directories(buffer_bench PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_options(buffer_bench PRIVATE -Wall -Wextra)