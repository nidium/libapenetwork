# Copyright 2016 Nidium Inc. All rights reserved.
# Use of this source code is governed by a MIT license
# that can be found in the LICENSE file.

# libapenetwork is built by the project that includes it (add_subdirectory), or alone :
#
#   cmake -G Ninja -B build [-DAPENETWORK_UNIT_TESTS=ON]
#   cmake --build build
#
# The including project can give c-ares (Linux), OpenSSL, zlib and LZ4 in a target named
# "apenetwork-deps" (and gtest in GTest::gtest_main). The ones of the system are used
# otherwise.
#
# On Windows, the events are polled by wepoll (https://github.com/piscisaureus/wepoll) :
# APENETWORK_WEPOLL_DIR is the directory of wepoll.c and wepoll.h.

cmake_minimum_required(VERSION 3.25)
project(libapenetwork LANGUAGES C CXX)

option(APENETWORK_UNIT_TESTS "Build the unit tests (gtest)" OFF)

if(NOT TARGET apenetwork-deps)
    find_package(OpenSSL 3.0 REQUIRED)
    find_package(ZLIB REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
    add_library(apenetwork-deps INTERFACE)
    target_link_libraries(apenetwork-deps INTERFACE
        PkgConfig::LZ4 OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
    # Apple's systems resolve names with the resolver of the system (ape_dns.c)
    if(NOT APPLE)
        pkg_check_modules(CARES REQUIRED IMPORTED_TARGET libcares)
        target_link_libraries(apenetwork-deps INTERFACE PkgConfig::CARES)
    endif()
endif()

add_library(apenetwork STATIC
    src/ape_array.c
    src/ape_buffer.c
    src/ape_dns.c
    src/ape_event_epoll.c
    src/ape_event_kqueue.c
    src/ape_event_wepoll.c
    src/ape_events.c
    src/ape_events_loop.c
    src/ape_hash.c
    src/ape_log.c
    src/ape_netlib.c
    src/ape_pool.c
    src/ape_port_windows.c
    src/ape_socket.c
    src/ape_ssl.c
    src/ape_timers_next.c
    src/ape_websocket.c)
target_include_directories(apenetwork PUBLIC src)
target_compile_definitions(apenetwork PUBLIC
    # Only the current API of OpenSSL
    OPENSSL_NO_DEPRECATED
    CARES_STATICLIB
    FD_SETSIZE=2048
    _GNU_SOURCE)
target_link_libraries(apenetwork PUBLIC apenetwork-deps)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(apenetwork PUBLIC -lm -lrt -lpthread)
endif()
if(APPLE)
    # The certificates of servers are checked by the system (ape_ssl.c : SecTrust)
    target_link_libraries(apenetwork PUBLIC "-framework Security" "-framework CoreFoundation")
endif()
if(WIN32)
    set(APENETWORK_WEPOLL_DIR "" CACHE PATH "Directory of wepoll.c and wepoll.h")
    if(NOT EXISTS "${APENETWORK_WEPOLL_DIR}/wepoll.c")
        message(FATAL_ERROR "wepoll not found : set APENETWORK_WEPOLL_DIR")
    endif()
    target_sources(apenetwork PRIVATE ${APENETWORK_WEPOLL_DIR}/wepoll.c)
    target_include_directories(apenetwork PUBLIC ${APENETWORK_WEPOLL_DIR})
    target_compile_definitions(apenetwork PUBLIC
        # open(), strerror()... : what POSIX names, without the warnings
        _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE _WINSOCK_DEPRECATED_NO_WARNINGS)
    target_link_libraries(apenetwork PUBLIC ws2_32 winmm bcrypt iphlpapi)
endif()

if(APENETWORK_UNIT_TESTS)
    if(NOT TARGET GTest::gtest_main)
        find_package(GTest REQUIRED)
    endif()
    add_executable(network-unittests
        tests/unittest_0.cpp
        tests/unittest_common.cpp
        tests/unittest_buffer.cpp
        tests/unittest_pool.cpp
        tests/unittest_array.cpp
        tests/unittest_hash.cpp
        tests/unittest_netlib.cpp
        tests/unittest_events.cpp
        tests/unittest_timersng.cpp
        tests/unittest_socket.cpp
        tests/unittest_dns.cpp
        tests/unittest_ssl.cpp
        tests/unittest_websocket.cpp
        tests/unittest_log.cpp)
    target_compile_features(network-unittests PRIVATE cxx_std_17)
    target_link_libraries(network-unittests PRIVATE apenetwork GTest::gtest_main)
endif()
