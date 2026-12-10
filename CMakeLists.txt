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

add_executable(command_dispatcher_test tests/command_dispatcher_test.cpp)

target_include_directories(command_dispatcher_test PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(command_dispatcher_test PRIVATE GTest::gtest_main Threads::Threads)
gtest_discover_tests(command_dispatcher_test)

add_executable(dispatcher_alloc_bench bench/dispatcher_alloc_bench/dispatcher_alloc_bench.cpp)

target_include_directories(dispatcher_alloc_bench PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(dispatcher_alloc_bench PRIVATE Threads::Threads)
