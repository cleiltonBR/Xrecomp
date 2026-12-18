cmake_minimum_required(VERSION 3.20)
project(apu_ring_test C)
# The AAudio output's SPSC ring (src/apu/apu_ring.h) is header-only, so
# this test needs no runtime link: wrap, short pop, clear, overflow and
# the pacing marks, exactly as the device callback runs them.
set(CMAKE_C_STANDARD 11)
add_executable(apu_ring_test test_main.c)
target_include_directories(apu_ring_test PRIVATE ../../src/apu)
enable_testing()
add_test(NAME apu_ring COMMAND apu_ring_test)
