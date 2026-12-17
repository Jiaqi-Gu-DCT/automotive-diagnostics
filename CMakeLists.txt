cmake_minimum_required(VERSION 3.16)
project(automotive_diagnostics LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DIAGNET_BUILD_TESTS "Build diagnet unit and integration tests" ON)
option(DIAGNET_BUILD_EXAMPLES "Build M1/M2/M4 example programs" ON)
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

add_library(uds
    src/uds/types.cpp
    src/uds/storage.cpp
    src/uds/did_store.cpp
    src/uds/dtc_store.cpp
    src/uds/security.cpp
    src/uds/flash.cpp
    src/uds/download_client.cpp
    src/uds/server.cpp
    src/uds/frame_codec.cpp
    src/uds/tcp_server.cpp
    src/uds/tcp_client.cpp
)
target_include_directories(uds PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(uds PUBLIC diagnet Threads::Threads)
target_compile_options(uds PRIVATE -Wall -Wextra -Wpedantic)

add_library(isotp
    src/isotp/codec.cpp
    src/isotp/transport.cpp
    src/isotp/socket_can.cpp
    src/isotp/endpoint.cpp
)
target_include_directories(isotp PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(isotp PUBLIC diagnet uds Threads::Threads)
target_compile_options(isotp PRIVATE -Wall -Wextra -Wpedantic)

add_library(doip
    src/doip/protocol.cpp
    src/doip/client.cpp
    src/doip/can_worker.cpp
    src/doip/gateway.cpp
)
target_include_directories(doip PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(doip PUBLIC isotp uds diagnet Threads::Threads)
target_compile_options(doip PRIVATE -Wall -Wextra -Wpedantic)

if(DIAGNET_BUILD_EXAMPLES)
    add_executable(m1_tcp_echo_server examples/tcp_echo_server.cpp)
    target_link_libraries(m1_tcp_echo_server PRIVATE diagnet)
    add_executable(m1_tcp_echo_client examples/tcp_echo_client.cpp)
    target_link_libraries(m1_tcp_echo_client PRIVATE diagnet)
    add_executable(m1_udp_echo examples/udp_echo.cpp)
    target_link_libraries(m1_udp_echo PRIVATE diagnet)
    add_executable(m2_ecu examples/m2_ecu.cpp)
    target_link_libraries(m2_ecu PRIVATE uds)
    add_executable(m2_tester examples/m2_tester.cpp)
    target_link_libraries(m2_tester PRIVATE uds)

    add_executable(m4_gateway examples/m4_gateway.cpp)
    target_link_libraries(m4_gateway PRIVATE doip)
    add_executable(m4_can_ecu examples/m4_can_ecu.cpp)
    target_link_libraries(m4_can_ecu PRIVATE isotp uds)
    add_executable(m4_tester examples/m4_tester.cpp)
    target_link_libraries(m4_tester PRIVATE doip)
    add_executable(bench_uds_latency examples/bench_uds_latency.cpp)
    target_link_libraries(bench_uds_latency PRIVATE doip uds)
    add_executable(bench_download examples/bench_download.cpp)
    target_link_libraries(bench_download PRIVATE doip uds)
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

    add_executable(uds_tests
        tests/test_uds_core.cpp
        tests/test_uds_storage.cpp
        tests/test_uds_network.cpp
    )
    target_link_libraries(uds_tests PRIVATE uds GTest::gtest GTest::gtest_main)
    target_compile_options(uds_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME uds_tests COMMAND uds_tests)

    add_executable(m4_tests
        tests/test_doip_protocol.cpp
        tests/test_doip_client.cpp
        tests/test_isotp.cpp
    )
    target_link_libraries(m4_tests PRIVATE doip GTest::gtest GTest::gtest_main)
    target_compile_options(m4_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME m4_tests COMMAND m4_tests)

    add_executable(m3_tests
        tests/test_flash.cpp
    )
    target_link_libraries(m3_tests PRIVATE uds GTest::gtest GTest::gtest_main)
    target_compile_options(m3_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME m3_tests COMMAND m3_tests)
endif()
