# Vendored hakuX HLE renderer (GPL-3.0-or-later, commit a6183db).
# The real build is src/gpu/hakux_deps.cmake (v24): it fetches the
# pinned deps (volk/glslang/nv2a_vsh_cpu/xxhash, hakux_sources.txt),
# renames volk hakuxvk_* and builds hakux_hle from here + the glib
# subset + xrecomp/hakux_stubs.c, Android-only, on by default
# (XBOXRECOMP_HAKUX, -PxbaHakux=0 leaves it out). This file only
# documents that; adding this directory directly builds nothing.
message(STATUS "hakux-hle: built via src/gpu/hakux_deps.cmake, not standalone")
