# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.5)
project(linux-serial-test C)

option(ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_executable(linux-serial-test
    linux-serial-test.c
    crc16.c
    protocol.c
    proto_io.c
    proto_txn.c
    proto_diag.c
)

set_source_files_properties(
    crc16.c
    protocol.c
    proto_io.c
    proto_txn.c
    proto_diag.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror"
)

if(ENABLE_SANITIZERS)
    target_compile_options(linux-serial-test PRIVATE -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined)
    target_link_options(linux-serial-test PRIVATE -fsanitize=address,undefined)
endif()

target_link_libraries(linux-serial-test rt)
install(TARGETS linux-serial-test DESTINATION bin)
