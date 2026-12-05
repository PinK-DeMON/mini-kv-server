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
# add_executable(lru_cache_test tests/lru_cache_test.cpp)
add_executable(lru_deep_dive_bench bench/lru_deep_dive_bench.cpp)
target_include_directories(lru_deep_dive_bench PRIVATE ${CMAKE_SOURCE_DIR}/include)
#target_link_libraries(lru_cache_test PRIVATE GTest::gtest_main Threads::Threads)

#include(GoogleTest)
#gtest_discover_tests(lru_cache_test)
# add_executable(main main.cpp parse_set_command.cpp)
# set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/bin)

include_directories(include)
# target_include_directories(main PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# target_compile_options(main PRIVATE -Wall -Wextra)