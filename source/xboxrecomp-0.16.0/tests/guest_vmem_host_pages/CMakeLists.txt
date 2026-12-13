cmake_minimum_required(VERSION 3.20)
project(guest_vmem_host_pages_test C)
# guest_vmem commits a 4 KB guest page on a host whose pages are wider
# (16 KB on Android 15+ and Apple Silicon): the commit must widen to the
# host pages it touches, or mprotect fails with EINVAL.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX guest_vmem path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(guest_vmem_host_pages_test test_main.c)
target_include_directories(guest_vmem_host_pages_test PRIVATE ../../src ../../src/kernel)
target_link_libraries(guest_vmem_host_pages_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME guest_vmem_host_pages COMMAND guest_vmem_host_pages_test)
