# GPU render back ends for the pushbuffer executor (XBA-27): OpenGL 3.3/4.1
# core on desktop POSIX, OpenGL ES 3.0 on Android, and Vulkan on Android
# (nv2a_vk.c, phase 1; a stub elsewhere, so the presenter can always ask).
# Selected at run time by RECOMP_GPU: vulkan picks Vulkan (falling back to
# GLES when no device answers), the GL back end is on by default on
# Android, RECOMP_GPU=0 picks the CPU rasteriser; elsewhere RECOMP_GPU=1
# turns GL on. Vulkan entry points are dlopened (libvulkan.so, or a custom
# driver's handle), so there is no -lvulkan; its headers come from the
# NDK sysroot.
#
#   macOS    system OpenGL framework, headless CGL context
#   Android  GLESv3 + EGL from the NDK
#   Linux    libepoxy (GL and EGL)
# Linux needs libepoxy through pkg-config. Without it (a consumer that turned
# pkg-config off, as tests/cmake_d3d8_consumer does, or no libepoxy) the back
# end is left out: the CPU rasteriser stays, RECOMP_GPU=1 has no effect.
if(NOT APPLE AND NOT ANDROID)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(XBOX_GPU_EPOXY QUIET epoxy)
    endif()
    if(NOT XBOX_GPU_EPOXY_FOUND)
        message(STATUS "xbox_gpu: libepoxy not found through pkg-config, GL render back end left out")
        return()
    endif()
endif()

# The hakuX renderer transplant's core (v24, third_party/hakux-hle,
# GPL-3.0-or-later): Android only (the vendored code is Android-shaped:
# log, system properties, hardware buffers), on by default there, with
# its deps fetched pinned by hakux_deps.cmake. OFF (or elsewhere) keeps
# the v23 shape: the tap + fallback, with only the shader generators
# linked for the self-check.
if(ANDROID)
    set(_xbr_hakux_default ON)
else()
    set(_xbr_hakux_default OFF)
endif()
option(XBOXRECOMP_HAKUX "Build the vendored hakuX renderer core" ${_xbr_hakux_default})
if(XBOXRECOMP_HAKUX AND ANDROID)
    enable_language(CXX)   # glslang is C++
    include(${CMAKE_CURRENT_SOURCE_DIR}/hakux_deps.cmake)
endif()

add_library(xbox_gpu STATIC
    nv2a_hakux.c
    nv2a_hakux_host.c
    nv2a_vk.c
    nv2a_gl.c
    nv2a_gl_context.c
    nv2a_gl_scale.c
    nv2a_gl_shader.c
    nv2a_gl_vsh.c
)
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
target_include_directories(xbox_gpu PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/hakux-hle
    ${XBOXRECOMP_SRC_DIR}
    ${XBOXRECOMP_SRC_DIR}/kernel
)
target_link_libraries(xbox_gpu PUBLIC xbox_kernel)
if(TARGET hakux_hle)
    target_link_libraries(xbox_gpu PUBLIC hakux_hle)
    target_compile_definitions(xbox_gpu PRIVATE XBOXRECOMP_HAKUX_CORE=1)
    target_include_directories(xbox_gpu PRIVATE
        ${XBOXRECOMP_HAKUX_XXHASH_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/hakux-hle/native/compat/glib)
else()
    target_sources(xbox_gpu PRIVATE
        ../../third_party/hakux-hle/hw/xbox/hle/shader/ff_gen.c
        ../../third_party/hakux-hle/hw/xbox/hle/shader/psh.c)
endif()
# The shader badge's counter (XBA-314): the warm-up and the programs compiled report into it.
include(${XBOXRECOMP_SRC_DIR}/platform/host_shader_progress.cmake)
# Threads: the shader worker (XBA-310), which compiles programs off the draw path in a shared context.
find_package(Threads REQUIRED)
target_link_libraries(xbox_gpu PUBLIC host_shader_progress Threads::Threads)
if(APPLE)
    target_link_libraries(xbox_gpu PUBLIC "-framework OpenGL")
elseif(ANDROID)
    target_link_libraries(xbox_gpu PUBLIC GLESv3 EGL ${CMAKE_DL_LIBS})
else()
    target_include_directories(xbox_gpu PRIVATE ${XBOX_GPU_EPOXY_INCLUDE_DIRS})
    target_link_libraries(xbox_gpu PUBLIC ${XBOX_GPU_EPOXY_LINK_LIBRARIES})
endif()
if(NOT MSVC)
    target_compile_options(xbox_gpu PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()
