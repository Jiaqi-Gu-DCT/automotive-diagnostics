cmake_minimum_required(VERSION 3.16)
project(automotive_diagnostics LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DIAGNET_BUILD_TESTS "Build diagnet unit and integration tests" ON)
option(DIAGNET_BUILD_EXAMPLES "Build M1 example programs" ON)
option(DIAGNET_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(DIAGNET_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)

add_library(diagnet
    src/buffer.cpp
    src/config.cpp
    src/event_loop.cpp
    src/logger.cpp
    src/socket.cpp
    src/tcp_client.cpp
    src/tcp_connection.cpp
    src/tcp_server.cpp
    src/udp_endpoint.cpp
)

target_include_directories(diagnet PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(diagnet PUBLIC Threads::Threads)
target_compile_options(diagnet PRIVATE -Wall -Wextra -Wpedantic)

if(DIAGNET_BUILD_EXAMPLES)
    add_executable(m1_tcp_echo_server examples/tcp_echo_server.cpp)
    target_link_libraries(m1_tcp_echo_server PRIVATE diagnet)

    add_executable(m1_tcp_echo_client examples/tcp_echo_client.cpp)
    target_link_libraries(m1_tcp_echo_client PRIVATE diagnet)

    add_executable(m1_udp_echo examples/udp_echo.cpp)
    target_link_libraries(m1_udp_echo PRIVATE diagnet)
endif()

if(DIAGNET_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    add_executable(diagnet_tests
        tests/test_buffer.cpp
        tests/test_config.cpp
        tests/test_event_loop.cpp
        tests/test_network.cpp
    )
    target_link_libraries(diagnet_tests PRIVATE diagnet GTest::gtest GTest::gtest_main)
    target_compile_options(diagnet_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME diagnet_tests COMMAND diagnet_tests)
endif()
