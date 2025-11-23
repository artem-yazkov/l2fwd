cmake_minimum_required(VERSION 3.10)
project(dpdk_fwd C)

set(CMAKE_C_STANDARD 11)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBDPDK REQUIRED libdpdk)

add_executable(l2fwd src/l2fwd.c)

target_include_directories(l2fwd PRIVATE
        ${DPDK_INCLUDE_DIRS})

target_compile_definitions(l2fwd PRIVATE
        EXE_NAME="$<TARGET_FILE_NAME:l2fwd>")

target_compile_options(l2fwd PRIVATE
        ${LIBDPDK_CFLAGS} -Wall -Wextra -Wpedantic)

target_link_libraries(l2fwd PRIVATE
        ${LIBDPDK_LDFLAGS})
