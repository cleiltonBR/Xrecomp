# The hakuX renderer transplant's dependencies and core library (v24).
#
# third_party/hakux-hle is the vendored renderer (cleiltonBR/hakuX
# a6183db, GPL-3.0-or-later); what it needs from outside that tree is
# fetched here from pinned tarballs, the same pattern as
# src/framegen/lsfg_sources.cmake: XBOXRECOMP_DEPS_DIR (shared with
# LSFG) or third_party/hakux-deps/ (git-ignored) holds
# <name>-<sha256:16>.tar.gz, verified by SHA-256, downloaded once when
# absent. Pins: hakux_sources.txt beside this file (hakuX's own
# revisions). Offline with nothing there: -DXBOXRECOMP_HAKUX=OFF
# (Android: -PxbaHakux=0) keeps the v23 tap/fallback without the core.
#
# volk is renamed hakuxvk_* in every file of this library (forced
# include generated from volk.h, like third_party/parallel-rdp's
# prdp_*): the LSFG bridge and parallel-rdp already carry their own
# volk globals in the same binary, and a third unrenamed copy would
# clash -- and worse, could be initialised with another renderer's
# driver. The transplant's volk is initialised only from
# hle_host_vk_loader() (the shared Turnip/system GIPA, nv2a_vk.c).
include_guard(GLOBAL)

get_filename_component(_xbr_hakux_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(DEFINED ENV{XBOXRECOMP_DEPS_DIR} AND NOT "$ENV{XBOXRECOMP_DEPS_DIR}" STREQUAL "")
    set(_xbr_hakux_deps_default "$ENV{XBOXRECOMP_DEPS_DIR}")
else()
    set(_xbr_hakux_deps_default "${_xbr_hakux_root}/third_party/hakux-deps")
endif()
set(XBOXRECOMP_HAKUX_DEPS_DIR "${_xbr_hakux_deps_default}" CACHE PATH
    "Where the pinned hakuX transplant tarballs are kept (src/gpu/hakux_sources.txt)")
set(_xbr_hakux_pins "${CMAKE_CURRENT_LIST_DIR}/hakux_sources.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_xbr_hakux_pins}")

function(_xbr_hakux_source name out)
    file(STRINGS "${_xbr_hakux_pins}" _lines REGEX "^${name} ")
    list(LENGTH _lines _n)
    if(NOT _n EQUAL 1)
        message(FATAL_ERROR "hakux_sources.txt: no single line for ${name}")
    endif()
    string(REPLACE " " ";" _f "${_lines}")
    list(GET _f 1 _sha)
    list(GET _f 2 _url)
    string(SUBSTRING "${_sha}" 0 16 _sha16)
    set(_tgz "${XBOXRECOMP_HAKUX_DEPS_DIR}/${name}-${_sha16}.tar.gz")
    file(MAKE_DIRECTORY "${XBOXRECOMP_HAKUX_DEPS_DIR}")
    file(LOCK "${XBOXRECOMP_HAKUX_DEPS_DIR}/.lock" GUARD FUNCTION TIMEOUT 600)
    if(EXISTS "${_tgz}")
        file(SHA256 "${_tgz}" _have)
        if(NOT _have STREQUAL _sha)
            message(WARNING "${_tgz}: SHA-256 ${_have}, expected ${_sha}: fetching it again")
            file(REMOVE "${_tgz}")
        endif()
    endif()
    if(NOT EXISTS "${_tgz}")
        # A tarball fetched by hand under its plain name (the v24
        # bring-up) is adopted once its hash matches the pin.
        file(GLOB _plain "${XBOXRECOMP_HAKUX_DEPS_DIR}/${name}-*.tar.gz")
        foreach(_p IN LISTS _plain)
            file(SHA256 "${_p}" _have)
            if(_have STREQUAL _sha)
                file(RENAME "${_p}" "${_tgz}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT EXISTS "${_tgz}")
        message(STATUS "hakuX transplant: fetching ${name} (${_url})")
        file(DOWNLOAD "${_url}" "${_tgz}.part" EXPECTED_HASH SHA256=${_sha}
             TLS_VERIFY ON STATUS _st)
        list(GET _st 0 _code)
        if(NOT _code EQUAL 0)
            list(GET _st 1 _msg)
            message(FATAL_ERROR "hakuX transplant: cannot fetch ${name} from ${_url}: ${_msg}\n"
                "Offline: put ${name}-${_sha16}.tar.gz into ${XBOXRECOMP_HAKUX_DEPS_DIR}, "
                "or build without the transplant core: -DXBOXRECOMP_HAKUX=OFF (Android: -PxbaHakux=0).")
        endif()
        file(RENAME "${_tgz}.part" "${_tgz}")
    endif()
    set(_dir "${CMAKE_BINARY_DIR}/hakux-src/${name}")
    if(NOT EXISTS "${_dir}/.xbr-sha256")
        set(_stamp "")
    else()
        file(READ "${_dir}/.xbr-sha256" _stamp)
    endif()
    if(NOT _stamp STREQUAL _sha)
        file(REMOVE_RECURSE "${_dir}" "${_dir}.x")
        file(ARCHIVE_EXTRACT INPUT "${_tgz}" DESTINATION "${_dir}.x")
        file(GLOB _top LIST_DIRECTORIES true "${_dir}.x/*")
        list(LENGTH _top _n)
        if(NOT _n EQUAL 1 OR NOT IS_DIRECTORY "${_top}")
            message(FATAL_ERROR "${_tgz}: expected one top folder")
        endif()
        file(RENAME "${_top}" "${_dir}")
        file(REMOVE_RECURSE "${_dir}.x")
        file(WRITE "${_dir}/.xbr-sha256" "${_sha}")
    endif()
    set(${out} "${_dir}" PARENT_SCOPE)
endfunction()

_xbr_hakux_source(volk _hakux_volk)
_xbr_hakux_source(glslang _hakux_glslang)
_xbr_hakux_source(nv2a_vsh_cpu _hakux_vsh)
_xbr_hakux_source(xxhash _hakux_xxhash)
# v25: the host write-tracking (nv2a_hakux_host.c, in xbox_gpu) hashes
# pages with the same pinned XXH3.
set(XBOXRECOMP_HAKUX_XXHASH_DIR "${_hakux_xxhash}" CACHE INTERNAL "")

# pbdraw.c/vsh.c include "subprojects/nv2a_vsh_cpu/src/..." (hakuX's
# NC_DEPS layout): reproduce that root with a link to the extracted tree.
set(_hakux_root "${CMAKE_BINARY_DIR}/hakux-src/root")
file(MAKE_DIRECTORY "${_hakux_root}/subprojects")
if(NOT EXISTS "${_hakux_root}/subprojects/nv2a_vsh_cpu/src/nv2a_vsh_cpu.h")
    file(REMOVE_RECURSE "${_hakux_root}/subprojects/nv2a_vsh_cpu")
    file(CREATE_LINK "${_hakux_vsh}" "${_hakux_root}/subprojects/nv2a_vsh_cpu"
         SYMBOLIC COPY_ON_ERROR)
endif()

# volk, renamed hakuxvk_* (see the header comment).
set(_hakux_rename "${CMAKE_CURRENT_BINARY_DIR}/hakux_volk_rename.h")
file(STRINGS "${_hakux_volk}/volk.h" _volk_vars REGEX "^extern PFN_vk[A-Za-z0-9_]+ vk[A-Za-z0-9_]+;")
file(STRINGS "${_hakux_volk}/volk.h" _volk_funcs REGEX "^[A-Za-z].* volk[A-Z][A-Za-z]*\\(")
set(_names "")
foreach(_l IN LISTS _volk_vars)
    string(REGEX REPLACE "^extern PFN_vk[A-Za-z0-9_]+ (vk[A-Za-z0-9_]+);.*" "\\1" _n "${_l}")
    list(APPEND _names ${_n})
endforeach()
foreach(_l IN LISTS _volk_funcs)
    string(REGEX REPLACE "^.* (volk[A-Z][A-Za-z]*)\\(.*$" "\\1" _n "${_l}")
    list(APPEND _names ${_n})
endforeach()
list(REMOVE_DUPLICATES _names)
list(LENGTH _names _count)
if(_count LESS 600)
    message(FATAL_ERROR "hakuX transplant: only ${_count} volk symbols found in volk.h")
endif()
set(_text "/* Generated by src/gpu/hakux_deps.cmake from volk 1.4.304's volk.h: volk's globals renamed hakuxvk_*. */\n")
string(APPEND _text "#ifndef HAKUX_VOLK_RENAME_H\n#define HAKUX_VOLK_RENAME_H\n")
foreach(_n IN LISTS _names)
    string(APPEND _text "#define ${_n} hakuxvk_${_n}\n")
endforeach()
string(APPEND _text "#endif\n")
file(CONFIGURE OUTPUT "${_hakux_rename}" CONTENT "${_text}")

add_library(hakux_volk STATIC "${_hakux_volk}/volk.c")
target_include_directories(hakux_volk PUBLIC "${_hakux_volk}")
# PRIVATE: a PUBLIC VK_NO_PROTOTYPES leaks into xbox_gpu, whose
# nv2a_vk.c defines it itself (macro-redefined warning).
target_compile_definitions(hakux_volk PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR)
target_compile_options(hakux_volk PRIVATE -include "${_hakux_rename}")
target_link_libraries(hakux_volk PUBLIC ${CMAKE_DL_LIBS})

# glslang: only the C interface shader/glsl_compile.c uses, with
# hakuX's own options (native/cmake/hle.cmake).
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(ENABLE_CTEST OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${_hakux_glslang}" "${CMAKE_CURRENT_BINARY_DIR}/hakux-glslang" EXCLUDE_FROM_ALL)

# The vendored core + hakuX's glib subset + the XRecomp stubs, built
# the way hakuX builds it: gnu11, no house -Werror, its defines.
# HAKUX_NO_PROPS=1: debug.hakux.* properties are hakuX's on-device
# knobs; the transplant reads RECOMP_* env instead (prop.h honours
# the env var, set in nv2a_hakux.c before anything polls).
set(_hle "${_xbr_hakux_root}/third_party/hakux-hle")
add_library(hakux_hle STATIC
    ${_hle}/hw/xbox/hle/hle.c
    ${_hle}/hw/xbox/hle/hitch.c
    ${_hle}/hw/xbox/hle/core/xbe.c
    ${_hle}/hw/xbox/hle/front/arena.c
    ${_hle}/hw/xbox/hle/front/fe.c
    ${_hle}/hw/xbox/hle/front/ring.c
    ${_hle}/hw/xbox/hle/mem/barrier.c
    ${_hle}/hw/xbox/hle/mem/guestmem.c
    ${_hle}/hw/xbox/hle/mem/pageuse.c
    ${_hle}/hw/xbox/hle/pb/kelvin.c
    ${_hle}/hw/xbox/hle/pb/pbdraw.c
    ${_hle}/hw/xbox/hle/pb/pbmode.c
    ${_hle}/hw/xbox/hle/pb/pbres.c
    ${_hle}/hw/xbox/hle/pb/pbstate.c
    ${_hle}/hw/xbox/hle/pb/pusher.c
    ${_hle}/hw/xbox/hle/shader/ff_gen.c
    ${_hle}/hw/xbox/hle/shader/ffhw.c
    ${_hle}/hw/xbox/hle/shader/glsl_compile.c
    ${_hle}/hw/xbox/hle/shader/psh.c
    ${_hle}/hw/xbox/hle/shader/vsh.c
    ${_hle}/hw/xbox/hle/tex/xdk_res.c
    ${_hle}/hw/xbox/hle/tex/xg_swizzle.c
    ${_hle}/hw/xbox/hle/uma/uma.c
    ${_hle}/hw/xbox/hle/util/thread.c
    ${_hle}/hw/xbox/hle/vk/back.c
    ${_hle}/hw/xbox/hle/vk/batch.c
    ${_hle}/hw/xbox/hle/vk/compat.c
    ${_hle}/hw/xbox/hle/vk/display.c
    ${_hle}/hw/xbox/hle/vk/draw.c
    ${_hle}/hw/xbox/hle/vk/gamma.c
    ${_hle}/hw/xbox/hle/vk/guest_ram.c
    ${_hle}/hw/xbox/hle/vk/pcache.c
    ${_hle}/hw/xbox/hle/vk/pipeasync.c
    ${_hle}/hw/xbox/hle/vk/quirks.c
    ${_hle}/hw/xbox/hle/vk/surf.c
    ${_hle}/hw/xbox/hle/vk/timeline.c
    ${_hle}/hw/xbox/hle/vk/vkdev.c
    ${_hle}/hw/xbox/hle/vk/zread.c
    ${_hle}/native/compat/glib/glib.c
    ${_hle}/xrecomp/hakux_stubs.c
    ${_hakux_vsh}/src/nv2a_vsh_disassembler.c
    ${_hakux_vsh}/src/nv2a_vsh_cpu.c
    ${_hakux_vsh}/src/nv2a_vsh_emulator.c
    ${_hakux_vsh}/src/nv2a_vsh_emulator_execution_state.c
)
target_include_directories(hakux_hle PUBLIC "${_hle}"
                           PRIVATE "${_hle}/native/compat/glib"
                                   "${_hakux_root}" "${_hakux_glslang}"
                                   "${_hakux_xxhash}")
target_compile_definitions(hakux_hle PUBLIC CONFIG_VULKAN=1 HAKUX_HLE_GPU=1
                           PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR)
set_target_properties(hakux_hle PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_options(hakux_hle PRIVATE
    -include "${_hakux_rename}"
    -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare
    -Wno-unused-variable -Wno-unused-but-set-variable)
target_link_libraries(hakux_hle PUBLIC hakux_volk glslang SPIRV
                      glslang-default-resource-limits android log z)
