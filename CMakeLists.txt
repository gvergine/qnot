# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(qnot VERSION 0.0.1 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

include(GNUInstallDirs)

option(QNOT_BUILD_TESTS "Build the host tests (not on QNX)" ON)

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    add_compile_definitions(_QNX_SOURCE)
    set(QNOT_SOCKET_LIBS socket)
    set(QNOT_BUILD_TESTS OFF)
else()
    add_compile_definitions(_GNU_SOURCE)
    set(QNOT_SOCKET_LIBS "")
    set(THREADS_PREFER_PTHREAD_FLAG ON)
    find_package(Threads REQUIRED)
endif()

add_compile_options(-Wall -Wextra)

# Transport module qnot-tcp.so: discovery over UDP multicast, messages over TCP.
# Built on every platform: the code is plain POSIX, so it is tested on Linux.
add_library(qnot-tcp MODULE src/transport/tcp/qnot_tcp.c)
target_include_directories(qnot-tcp PRIVATE include)
target_compile_options(qnot-tcp PRIVATE -fvisibility=hidden)
set_target_properties(qnot-tcp PROPERTIES PREFIX "")
target_link_libraries(qnot-tcp PRIVATE ${QNOT_SOCKET_LIBS} $<$<NOT:$<PLATFORM_ID:QNX>>:Threads::Threads>)

# The daemon needs the QNX resource manager library.
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    add_executable(qnotd src/qnotd/qnotd.c)
    target_include_directories(qnotd PRIVATE include)
    install(TARGETS qnotd RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})
endif()

# Installed in lib/ so that banitsa's stage (and mkifs) finds it by name;
# the buildfile places it in /lib/dll on the target.
install(TARGETS qnot-tcp LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/qnot/transport.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/qnot)

if(QNOT_BUILD_TESTS)
    enable_testing()
    add_executable(test_discovery tests/test_discovery.c)
    target_include_directories(test_discovery PRIVATE include)
    target_link_libraries(test_discovery PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    add_dependencies(test_discovery qnot-tcp)
    add_test(NAME discovery COMMAND test_discovery $<TARGET_FILE:qnot-tcp>)

    add_executable(test_messages tests/test_messages.c)
    target_include_directories(test_messages PRIVATE include)
    target_link_libraries(test_messages PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    add_dependencies(test_messages qnot-tcp)
    add_test(NAME messages COMMAND test_messages $<TARGET_FILE:qnot-tcp>)
endif()
