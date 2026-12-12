# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(qnot VERSION 0.2.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

include(GNUInstallDirs)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "QNX")
    message(FATAL_ERROR "qnot targets QNX 8: configure with a QNX toolchain "
        "(cmake --preset qnx-x86_64 or qnx-aarch64le)")
endif()
add_compile_definitions(_QNX_SOURCE)

add_compile_options(-Wall -Wextra)

# Transport module qnot-tcp.so: discovery over UDP multicast, messages over TCP.
add_library(qnot-tcp MODULE src/transport/tcp/qnot_tcp.c)
target_include_directories(qnot-tcp PRIVATE include)
target_compile_options(qnot-tcp PRIVATE -fvisibility=hidden)
set_target_properties(qnot-tcp PROPERTIES PREFIX "")
target_link_libraries(qnot-tcp PRIVATE socket)

# The daemon.
add_executable(qnotd src/qnotd/qnotd.c src/qnotd/client.c
    src/qnotd/server.c)
target_include_directories(qnotd PRIVATE include)
target_compile_definitions(qnotd PRIVATE QNOT_VERSION="${PROJECT_VERSION}")
install(TARGETS qnotd RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

# Test resource manager.
add_executable(qnot-testrm src/testrm/qnot_testrm.c)
install(TARGETS qnot-testrm RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

# Checks for files and devices on other nodes, used by tests/lab.
add_executable(qnot-check tests/qnx/qnot_check.c tests/qnx/qnot_equal.c)
target_link_libraries(qnot-check PRIVATE socket)
target_include_directories(qnot-check PRIVATE src)
install(TARGETS qnot-check RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# Demo.
install(PROGRAMS tests/qnx/snowball.sh DESTINATION ${CMAKE_INSTALL_BINDIR})

# Installed in lib/, where mkifs finds it by name; the buildfile places it in
# /lib/dll on the target.
install(TARGETS qnot-tcp LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/qnot/transport.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/qnot)
