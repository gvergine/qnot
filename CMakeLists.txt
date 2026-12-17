# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(qnot VERSION 0.8.0 LANGUAGES C)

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

# The text of the QNX utility "use". usage.h has the same text for the option -h.
find_program(USEMSG usemsg REQUIRED)
function(qnot_usage target name file)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${file})
    add_custom_command(TARGET ${target} POST_BUILD VERBATIM
        COMMAND ${USEMSG} -iVERSION=${PROJECT_VERSION} $<TARGET_FILE:${target}>
            ${CMAKE_CURRENT_SOURCE_DIR}/${file})
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/${file})
    file(READ ${file} text)
    string(REPLACE "%C" "${name}" text "${text}")
    string(REPLACE "\\" "\\\\" text "${text}")
    string(REPLACE "\"" "\\\"" text "${text}")
    string(REPLACE "\n" "\\n\"\n    \"" text "${text}")
    set(dir ${CMAKE_CURRENT_BINARY_DIR}/usage/${target})
    file(WRITE ${dir}/usage.h "static const char USAGE[] =\n    \"${text}\";\n")
    target_include_directories(${target} PRIVATE ${dir})
endfunction()

# Transport modules: discovery over UDP multicast, messages over TCP or SCTP.
foreach(proto tcp sctp)
    add_library(qnot-${proto} MODULE src/transport/ip/ip.c
        src/transport/${proto}/qnot_${proto}.c)
    target_include_directories(qnot-${proto} PRIVATE include)
    target_compile_options(qnot-${proto} PRIVATE -fvisibility=hidden)
    set_target_properties(qnot-${proto} PROPERTIES PREFIX "")
    target_link_libraries(qnot-${proto} PRIVATE socket)
    qnot_usage(qnot-${proto} qnot-${proto}.so src/transport/${proto}/qnot-${proto}.use)
endforeach()

# The daemon.
add_executable(qnotd src/qnotd/qnotd.c src/qnotd/client.c
    src/qnotd/server.c src/qnotd/link.c src/qnotd/config.c
    src/qnotd/rights.c src/qnotd/policy.c src/qnotd/tls.c)
target_link_libraries(qnotd PRIVATE secpol ssl crypto slog2)
target_include_directories(qnotd PRIVATE include)
target_compile_definitions(qnotd PRIVATE QNOT_VERSION="${PROJECT_VERSION}")
qnot_usage(qnotd qnotd src/qnotd/qnotd.use)
install(TARGETS qnotd RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

# Executes the requests of another node, started by qnotd.
add_executable(qnot-agent src/qnot-agent/agent.c src/qnot-agent/files.c
    src/qnot-agent/run.c src/qnot-agent/paths.c)
target_include_directories(qnot-agent PRIVATE include src/qnotd)
target_link_libraries(qnot-agent PRIVATE slog2)
install(TARGETS qnot-agent RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

# Runs a command on another node.
add_executable(qnot-on src/qnot-on/qnot_on.c)
target_include_directories(qnot-on PRIVATE include)
target_compile_definitions(qnot-on PRIVATE QNOT_VERSION="${PROJECT_VERSION}")
qnot_usage(qnot-on qnot-on src/qnot-on/qnot-on.use)
install(TARGETS qnot-on RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# Test resource manager.
add_executable(qnot-testrm src/testrm/qnot_testrm.c)
install(TARGETS qnot-testrm RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

# Checks for files and devices on other nodes, used by tests/lab.
add_executable(qnot-check tests/qnx/qnot_check.c tests/qnx/qnot_equal.c
               tests/qnx/qnot_middle.c tests/qnx/lab_net.c)
target_link_libraries(qnot-check PRIVATE socket ssl crypto)
target_include_directories(qnot-check PRIVATE src)
install(TARGETS qnot-check RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# Sets the clock of an aarch64le lab node from the clock of QEMU.
add_executable(qnot-rtc tests/qnx/qnot_rtc.c)
install(TARGETS qnot-rtc RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})

# Makes memory allocations fail, used by tests/lab with LD_PRELOAD.
add_library(qnot-nomem MODULE tests/qnx/qnot_nomem.c)
set_target_properties(qnot-nomem PROPERTIES PREFIX "")
install(TARGETS qnot-nomem LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})

# Tries to get more rights inside of qnotd and qnot-agent, in the same way.
add_library(qnot-escape MODULE tests/qnx/qnot_escape.c)
target_link_libraries(qnot-escape PRIVATE secpol)
set_target_properties(qnot-escape PROPERTIES PREFIX "")
install(TARGETS qnot-escape LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})

# Demo.
install(PROGRAMS tests/qnx/snowball.sh DESTINATION ${CMAKE_INSTALL_BINDIR})

# Installed in lib/, where mkifs finds it by name; the buildfile places it in
# /lib/dll on the target.
install(TARGETS qnot-tcp qnot-sctp LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/qnot/transport.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/qnot)
