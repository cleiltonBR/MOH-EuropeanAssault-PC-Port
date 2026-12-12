cmake_minimum_required(VERSION 3.20)
project(heap_audit_test C)
# Round 8 regression (2026-12-06): the 16:57 device log proved the guest
# CRT heap's free lists are corrupt -- bin 26 has a node whose flink is
# 0x0003118D, a guest code address the allocator can never write into a
# flink slot -- and the allocator's own walks only cover bin 0's list,
# so the spin is in the heap-grow path (sub_001F2470 -> sub_001F19DF),
# whose region-descriptor list (headed at heap+0x38) no auditor had
# ever checked. Links the real heap_audit.c (pure C, no platform deps)
# and pins both auditors on a fake heap: bin 26 verbatim, all-bins
# scanning, cyclic/out-of-range/zero-header/blink cases, and the
# region list (well-formed, cyclic, out-of-range).
set(CMAKE_C_STANDARD 11)
add_executable(heap_audit_test test_main.c
    ../../../../android/app/src/main/cpp/heap_audit.c)
target_include_directories(heap_audit_test PRIVATE
    ../../../../android/app/src/main/cpp)
target_compile_options(heap_audit_test PRIVATE -Wall -Wextra -Wpedantic)
enable_testing()
add_test(NAME heap_audit_test COMMAND heap_audit_test)
