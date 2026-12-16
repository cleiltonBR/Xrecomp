cmake_minimum_required(VERSION 3.20)

# Xbox Kernel Replacement Layer
# Replaces 147 Xbox kernel imports with Win32 equivalents.
# Memory layout, file I/O, threading, synchronization, crypto, HAL.

set(KERNEL_SOURCES
    kernel_path.c
    kernel_pool.c
    kernel_rtl.c
    kernel_memory.c
    kernel_file.c
    kernel_disc.c
    kernel_missing.c
    kernel_thread.c
    kernel_sync.c
    kernel_ksync.c
    kernel_stub_report.c
    kernel_stub_table.c
    kernel_hal.c
    kernel_guest_cpu.c
    kernel_xbox.c
    kernel_reboot.c
    kernel_ob.c
    kernel_io.c
    kernel_crypto.c
    kernel_thunks.c
    kernel_bridge.c
    kernel_wait_stats.c
    kernel_park.c
    xbox_resume.c
    kernel_kobj_state.c
    xbox_memory_layout.c
    xbox_nic.c
    xbox_xbe_sections.c
    xbox_seh.c
    xbox_seh_fault.c
    xbox_cheats.c
    xbox_mods.c
    guest_vmem.c
    icall_feedback.c
    recomp_trace.c
    recomp_discovery.c
    recomp_xdk_defaults.c
    recomp_d3d_service.c
    recomp_smc.c
    xbox_interp.c
    recomp_stack_switch.c
    recomp_status.c
    prep_progress.c
    recomp_diff.c
    nv2a_pb_scan.c
    nv2a_pb_exec.c
    nv2a_raw.c
    nv2a_coverage.c
    nv2a_flip_hold.c
    nv2a_vsh_interp.c
    nv2a_combiner.c
    guest_clock.c
    xbox_dev_state.c
)

# The x86 interpreter (XBA-303): GNU C (recomp_types.h's generated-code path).
if(NOT MSVC)
    list(APPEND KERNEL_SOURCES xbox_interp_core.c)
    set_source_files_properties(xbox_interp_core.c PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../../templates/runtime")
endif()

# Save states (XBA-245): the XBXS container writes recomp_states slot files,
# which only POSIX hosts build (xbr_host_core).
if(NOT WIN32)
    list(APPEND KERNEL_SOURCES xbox_state.c xbox_state_guest.c xbox_state_service.c)
endif()

add_library(xbox_kernel STATIC ${KERNEL_SOURCES})

# The toolkit version a save state records (a state from another toolkit is refused).
if(NOT WIN32)
    if(xboxrecomp_VERSION)
        set(_xbr_state_version "${xboxrecomp_VERSION}")
    else()
        set(_xbr_state_version "unknown")
    endif()
    set_source_files_properties(xbox_state.c PROPERTIES
        COMPILE_DEFINITIONS "XBOXRECOMP_TOOLKIT_VERSION=\"${_xbr_state_version}\"")
endif()

# See src/platform/CMakeLists.txt: resolve src/ relative to this file, not via
# CMAKE_SOURCE_DIR, which is the consuming project's root under add_subdirectory().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

target_include_directories(xbox_kernel PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${XBOXRECOMP_SRC_DIR}
)

if(WIN32)
    # platform is an INTERFACE target on Windows: it contributes the src/
    # include path that "platform/xbox_winnt.h" resolves against.
    target_link_libraries(xbox_kernel PUBLIC platform kernel32 bcrypt)
else()
    # POSIX: platform layer (host primitives). No OpenSSL: kernel_crypto.c has
    # its own SHA-1 / RC4 / HMAC, and nothing else called into libcrypto.
    target_link_libraries(xbox_kernel PUBLIC platform)
endif()

if(MSVC)
    target_compile_options(xbox_kernel PRIVATE /W4 /WX- /O2 /GS- /Gy)
    target_compile_definitions(xbox_kernel PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(xbox_kernel PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

# D: read in place from a disc image (kernel_disc.c, XBA-126): src/xiso's
# sources (plain, split, CSO / ZSO / CCI). POSIX only, as src/xiso is.
if(NOT WIN32)
    if(NOT TARGET xiso)
        add_subdirectory(${XBOXRECOMP_SRC_DIR}/xiso ${CMAKE_CURRENT_BINARY_DIR}/xiso)
    endif()
    target_link_libraries(xbox_kernel PUBLIC xiso)
endif()

# The trapped-MMIO dispatch (xbox_VehMmioFault, xbox_PosixMmioFault) routes
# to the APU and the USB OHCI models. Link-only: both already call back into
# the kernel, and CMake repeats static libraries in such a cycle.
target_link_libraries(xbox_kernel PRIVATE xbox_apu xbox_usb)

target_compile_definitions(xbox_kernel PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
