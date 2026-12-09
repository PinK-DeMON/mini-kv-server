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

add_executable(resp_parser_test tests/resp_parser_test.cpp)

target_include_directories(resp_parser_test PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(resp_parser_test PRIVATE GTest::gtest_main Threads::Threads)
gtest_discover_tests(resp_parser_test)
