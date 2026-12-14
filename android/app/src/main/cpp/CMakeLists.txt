cmake_minimum_required(VERSION 3.22.1)
project(moh_android LANGUAGES C CXX)

set(XBOXRECOMP_PLATFORM_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../source/xboxrecomp-0.16.0/src/platform")

add_subdirectory(
    "${XBOXRECOMP_PLATFORM_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-platform")

# Android's audio device backend is native AAudio, not the desktop SDL2 path.
get_filename_component(XBOXRECOMP_APU_DIR "${XBOXRECOMP_PLATFORM_DIR}/../apu" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_APU_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-apu")

# Android uses the shared input state and the Xbox USB OHCI model without
# pulling in the desktop SDL window/event loop.
get_filename_component(XBOXRECOMP_INPUT_DIR "${XBOXRECOMP_PLATFORM_DIR}/../input" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_INPUT_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-input")

get_filename_component(XBOXRECOMP_NV2A_DIR "${XBOXRECOMP_PLATFORM_DIR}/../nv2a" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_NV2A_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-nv2a")

get_filename_component(XBOXRECOMP_USB_DIR "${XBOXRECOMP_PLATFORM_DIR}/../usb" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_USB_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-usb")

get_filename_component(XBOXRECOMP_KERNEL_DIR "${XBOXRECOMP_PLATFORM_DIR}/../kernel" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_KERNEL_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-kernel")

get_filename_component(XBOXRECOMP_D3D_DIR "${XBOXRECOMP_PLATFORM_DIR}/../d3d" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_D3D_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-d3d")

get_filename_component(XBOXRECOMP_VIDEO_DIR "${XBOXRECOMP_PLATFORM_DIR}/../video" ABSOLUTE)
add_subdirectory(
    "${XBOXRECOMP_VIDEO_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/xboxrecomp-video")

add_library(moh_android SHARED native_entry.cpp)
# Android pad-state injection (touch / gamepad / autopilot -> xbox_InputGetState).
# Round 8: heap auditors (bin free lists + region-descriptor list) as a
# separate translation unit so the host test suite (tests/heap_audit)
# can pin them with a fake heap; the .so links the same code.
target_sources(moh_android PRIVATE moh_android_input.c heap_audit.c)
target_compile_features(moh_android PRIVATE cxx_std_17)
target_compile_options(moh_android PRIVATE -Wall -Wextra -Wpedantic)
# Keep the APU before the kernel archive: its implementation consumes kernel
# memory-layout and platform primitives. This also makes the native AAudio
# dependency part of the final Android shared library.
target_link_libraries(moh_android PRIVATE
    "-Wl,--start-group"
    platform
    xbox_apu
    xbox_kernel
    xbox_d3d8
    xbox_input
    xbox_usb
    xbox_nv2a
    xbox_video
    "-Wl,--end-group"
    android
    aaudio
    EGL
    GLESv3
    log
)
target_compile_definitions(moh_android PRIVATE MOH_ANDROID_PLATFORM_LINKED=1)

# Compile and link the private generated game code for ARM64 when the
# workflow supplies its source archive. The Android runtime now performs XBE
# section mapping, kernel/thunk initialization and guarded entry-point dispatch.
# Keep this opt-in for local builds that do not have access to the private source.
option(MOH_BUILD_GENERATED_RECOMP "Compile private generated game code for Android ARM64" OFF)
set(RECOMP_GEN_DIR "" CACHE PATH "Private directory containing generated recompilation C sources")
set(RECOMP_ROOT_DIR "" CACHE PATH "Private recompilation root containing dispatcher and unresolved stubs")
if(MOH_BUILD_GENERATED_RECOMP)
    # Lote A (2026-12-13): the XRecomp-generated game code ships in the
    # private repo as a base64 tarball (the connector cannot push the
    # binary zip). When present it wins over recompilation.zip, so one
    # CI run builds exactly the Lote A gen; remove the archive from the
    # private repo to fall back. The boot log line [LOTE-A] says which
    # gen a build carries.
    set(MOH_LOTE_A_ARCHIVE "$ENV{GITHUB_WORKSPACE}/private-generated/recompilation-lote-a.tar.gz.b64.00")
    if(EXISTS "${MOH_LOTE_A_ARCHIVE}")
        set(MOH_LOTE_A_DIR "${CMAKE_CURRENT_BINARY_DIR}/lote-a-gen")
        file(MAKE_DIRECTORY "${MOH_LOTE_A_DIR}")
        execute_process(
            COMMAND bash -c "cat \"$ENV{GITHUB_WORKSPACE}/private-generated/recompilation-lote-a.tar.gz.b64.\"?? | base64 -d | tar --no-same-owner -xz -C '${MOH_LOTE_A_DIR}'"
            RESULT_VARIABLE MOH_LOTE_A_RC)
        if(NOT MOH_LOTE_A_RC EQUAL 0)
            message(FATAL_ERROR "Lote A archive decode failed (${MOH_LOTE_A_RC})")
        endif()
        set(RECOMP_GEN_DIR "${MOH_LOTE_A_DIR}/gen")
        set(RECOMP_ROOT_DIR "${MOH_LOTE_A_DIR}/gen")
        add_compile_definitions(MOH_LOTE_A_XRECOMP_GEN=1)
        # moh_android was created above, so the directory definition does
        # not reach native_entry.cpp's boot log; add it to the target.
        target_compile_definitions(moh_android PRIVATE MOH_LOTE_A_XRECOMP_GEN=1)
        message(STATUS "Lote A: using XRecomp-generated code from ${MOH_LOTE_A_ARCHIVE}")
    endif()
    if(NOT ANDROID OR NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
        message(FATAL_ERROR "MOH_BUILD_GENERATED_RECOMP requires an Android arm64-v8a build")
    endif()
    if(NOT RECOMP_GEN_DIR OR NOT EXISTS "${RECOMP_GEN_DIR}/recomp_funcs.h"
       OR NOT EXISTS "${RECOMP_GEN_DIR}/recomp_types.h")
        message(FATAL_ERROR "RECOMP_GEN_DIR must contain private recomp_funcs.h and recomp_types.h")
    endif()
    file(GLOB MOH_RECOMP_GENERATED_SOURCES CONFIGURE_DEPENDS "${RECOMP_GEN_DIR}/*.c")
    if(NOT MOH_RECOMP_GENERATED_SOURCES)
        message(FATAL_ERROR "No generated game C sources found in RECOMP_GEN_DIR")
    endif()
    if(NOT RECOMP_ROOT_DIR OR NOT EXISTS "${RECOMP_ROOT_DIR}/recomp_dispatch.c"
       OR NOT EXISTS "${RECOMP_ROOT_DIR}/recomp_stubs_unresolved.c")
        message(FATAL_ERROR "RECOMP_ROOT_DIR must contain recomp_dispatch.c and recomp_stubs_unresolved.c")
    endif()
    list(APPEND MOH_RECOMP_GENERATED_SOURCES
        "${RECOMP_ROOT_DIR}/recomp_dispatch.c"
        "${RECOMP_ROOT_DIR}/recomp_stubs_unresolved.c"
    )
    add_library(moh_generated_recomp_arm64 STATIC ${MOH_RECOMP_GENERATED_SOURCES})
    get_filename_component(MOH_GAME_SRC_DIR
        "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../source/mygame/src" ABSOLUTE)
    get_filename_component(XBOXRECOMP_SRC_DIR "${XBOXRECOMP_PLATFORM_DIR}/.." ABSOLUTE)
    target_sources(moh_generated_recomp_arm64 PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/recomp_android_hooks.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/recomp_android_game_hooks.c"
        "${MOH_GAME_SRC_DIR}/game_patches.c"
    )
    target_include_directories(moh_generated_recomp_arm64 PRIVATE
        "${RECOMP_ROOT_DIR}"
        "${RECOMP_GEN_DIR}"
        "${MOH_GAME_SRC_DIR}"
        "${XBOXRECOMP_SRC_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_compile_definitions(moh_generated_recomp_arm64 PRIVATE
        RECOMP_GENERATED_CODE=1
        MOH_ANDROID_RUNTIME=1
        # Lote A: the gen's TLS-slot fast path needs API 29+ and real ELF
        # TLS; this build is minSdk 26 with emulated TLS, so g_cpu is
        # reached the plain way, exactly like the runtime reaches it.
        RECOMP_CPU_SLOT=0
    )
    target_compile_options(moh_generated_recomp_arm64 PRIVATE
        -include "${CMAKE_CURRENT_SOURCE_DIR}/recomp_sse_compat.h"
        -Wall -Wextra -Wno-parentheses-equality
        -Wno-unused-label
        -Wno-unused-variable
        -Wno-unused-but-set-variable
        -Wno-macro-redefined
        -Wno-gnu-anonymous-struct
    )
    target_link_libraries(moh_generated_recomp_arm64 PRIVATE m)
    add_dependencies(moh_android moh_generated_recomp_arm64)
    # The kernel bridge resolves guest-created threads through recomp_lookup().
    # Link the generated dispatcher now that Android guest memory and kernel
    # startup are wired. Repeat the runtime archives to resolve the static
    # kernel <-> generated-code dependency cycle.
    target_include_directories(moh_android PRIVATE
        "${RECOMP_ROOT_DIR}"
        "${RECOMP_GEN_DIR}"
    )
    target_link_libraries(moh_android PRIVATE
        "-Wl,--start-group"
        moh_generated_recomp_arm64
        xbox_kernel
        xbox_apu
        xbox_d3d8
        platform
        "-Wl,--end-group"
    )
    target_compile_definitions(moh_android PRIVATE
        MOH_GENERATED_RECOMP_COMPILED=1
        MOH_GENERATED_RECOMP_LINKED=1
    )
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/recomp_sse_compat_test.cmake")
