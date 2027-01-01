# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.10)
project(linux-serial-test LANGUAGES C CXX)

option(ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(BUILD_CPP_GATEWAY "Build v2 C++17 epoll/TCP/IPC gateway daemon and CLI" ON)
option(BUILD_TESTS "Build C/C++ unit tests" ON)

# Reusable pure-C99 protocol/IO/transaction/diagnostic core (zero C++ dependency)
add_library(serial_proto_core STATIC
    crc16.c
    protocol.c
    proto_io.c
    proto_txn.c
    proto_diag.c
)
set_target_properties(serial_proto_core PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(serial_proto_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(serial_proto_core PRIVATE -Wall -Wextra -Wpedantic -Werror)

# Upstream-compatible pure C executable (100% compatible with v1 & upstream CLI)
add_executable(linux-serial-test
    linux-serial-test.c
)
target_link_libraries(linux-serial-test PRIVATE serial_proto_core rt)

set(ALL_SANITIZED_TARGETS serial_proto_core linux-serial-test)

if(BUILD_TESTS)
    foreach(CTEST IN ITEMS test_crc16 test_protocol test_parser test_proto_io test_proto_txn test_proto_diag)
        add_executable("${CTEST}" "tests/${CTEST}.c")
        target_link_libraries("${CTEST}" PRIVATE serial_proto_core rt)
        target_compile_options("${CTEST}" PRIVATE -Wall -Wextra -Werror)
        list(APPEND ALL_SANITIZED_TARGETS "${CTEST}")
    endforeach()
endif()

# v2 C++17 epoll + timerfd + signalfd + TCP + Unix Domain Socket IPC gateway
if(BUILD_CPP_GATEWAY)
    find_package(Threads REQUIRED)
    add_library(serial_gateway_core STATIC
        cpp/epoll_reactor.cpp
        cpp/diag_gateway.cpp
    )
    target_compile_features(serial_gateway_core PUBLIC cxx_std_17)
    set_target_properties(serial_gateway_core PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(serial_gateway_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/cpp")
    target_link_libraries(serial_gateway_core PUBLIC serial_proto_core Threads::Threads rt)
    target_compile_options(serial_gateway_core PRIVATE -Wall -Wextra -Wpedantic -Werror)

    add_executable(serial-diagd cpp/serial_diagd_main.cpp)
    target_link_libraries(serial-diagd PRIVATE serial_gateway_core)
    target_compile_options(serial-diagd PRIVATE -Wall -Wextra -Wpedantic -Werror)

    add_executable(serial-diag-ctl cpp/serial_diag_ctl_main.cpp)
    target_compile_features(serial-diag-ctl PRIVATE cxx_std_17)
    set_target_properties(serial-diag-ctl PROPERTIES CXX_EXTENSIONS OFF)
    target_include_directories(serial-diag-ctl PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cpp")
    target_compile_options(serial-diag-ctl PRIVATE -Wall -Wextra -Wpedantic -Werror)

    list(APPEND ALL_SANITIZED_TARGETS serial_gateway_core serial-diagd serial-diag-ctl)

    if(BUILD_TESTS)
        add_executable(test_cpp_gateway tests/test_cpp_gateway.cpp)
        target_link_libraries(test_cpp_gateway PRIVATE serial_gateway_core)
        target_compile_options(test_cpp_gateway PRIVATE -Wall -Wextra -Wpedantic -Werror)
        list(APPEND ALL_SANITIZED_TARGETS test_cpp_gateway)
    endif()
endif()

if(ENABLE_SANITIZERS)
    foreach(TGT IN LISTS ALL_SANITIZED_TARGETS)
        target_compile_options("${TGT}" PRIVATE -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined)
        target_link_options("${TGT}" PRIVATE -fsanitize=address,undefined)
    endforeach()
elseif(ENABLE_TSAN)
    foreach(TGT IN LISTS ALL_SANITIZED_TARGETS)
        target_compile_options("${TGT}" PRIVATE -g -O1 -fno-omit-frame-pointer -fsanitize=thread)
        target_link_options("${TGT}" PRIVATE -fsanitize=thread)
    endforeach()
endif()

install(TARGETS linux-serial-test DESTINATION bin)
if(BUILD_CPP_GATEWAY)
    install(TARGETS serial-diagd serial-diag-ctl DESTINATION bin)
endif()
