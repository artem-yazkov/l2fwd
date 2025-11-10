cmake_minimum_required(VERSION 4.0)
project(dpdk_fwd C)

set(CMAKE_C_STANDARD 11)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBDPDK REQUIRED libdpdk)

add_compile_options(${LIBDPDK_CFLAGS} -Wall -Wextra -g)
link_libraries(${LIBDPDK_LDFLAGS})

add_executable(l2fwd src/l2fwd.c)
add_executable(l2fwd-tester src/l2fwd-tester.c)
