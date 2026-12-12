cmake_minimum_required(VERSION 3.20)
project(apu_lifecycle_test C)
# mcpx_apu_init_standalone / mcpx_apu_shutdown more than once in a process:
# the DSP doorbell gate and its configuration start fresh on every init, and
# shutdown releases the GP/EP state once, after the frame thread has stopped.
# The doorbell thread also clears the doorbell while the frame thread is
# paused, which is the only thing that can clear it there.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_lifecycle_test test_main.c)
target_include_directories(apu_lifecycle_test PRIVATE ../../src ../../src/apu)
# test_main.c defines every xa2_* function, so no host audio device is opened.
target_link_libraries(apu_lifecycle_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME apu_lifecycle COMMAND apu_lifecycle_test)
