cmake_minimum_required(VERSION 3.20)
project(cs_reentry_test C)
# Round 6 regression (2026-12-06): the main thread's re-entry of a guest
# critical section it already holds must succeed -- Win32 critical sections
# are recursive -- even when the underlying pthread mutex refuses its owner.
# The 15:47 device log froze with the main thread holding the heap lock
# 0x00F81610 (Threads: holds=0x00F81610, cs_enters=621, cs_leaves=620) and
# blocked re-entering it from malloc (blocked_caller=0x001F2D1A).
#
# Links the real kernel_rtl.c plus the platform shim; the bridge and
# guest-CPU collaborators are stubs in test_main.c. The healthy-path cases
# drive the real xbox_RtlEnter/LeaveCriticalSection. The defective-mutex
# case cannot be produced through the real shadow table (it always creates
# a recursive mutex), so it pins the round-6 fast-path DECISION with a
# faithful replica and a non-recursive mutex stand-in.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX shadow CS table")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(cs_reentry_test test_main.c ../../src/kernel/kernel_rtl.c)
target_include_directories(cs_reentry_test PRIVATE
    ../../src ../../src/kernel ../../src/platform)
target_link_libraries(cs_reentry_test PRIVATE platform m pthread)
enable_testing()
add_test(NAME cs_reentry_test COMMAND cs_reentry_test)
