cmake_minimum_required(VERSION 3.20)
project(nv2a_vk_cull_test C)
# nv2a_vk.h cull/front-face mapping against the GLES oracle: header-only.
set(CMAKE_C_STANDARD 11)
add_executable(nv2a_vk_cull_test test_main.c)
target_include_directories(nv2a_vk_cull_test PRIVATE ../../src/gpu)
enable_testing()
add_test(NAME nv2a_vk_cull_test COMMAND nv2a_vk_cull_test)
