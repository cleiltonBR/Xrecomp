cmake_minimum_required(VERSION 3.20)
project(apu_mixdown_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_mixdown_test test_main.c)
target_include_directories(apu_mixdown_test PRIVATE ../../src ../../src/apu)
# The whole runtime: the APU delivers its interrupt and resolves physical
# addresses through the kernel.
target_link_libraries(apu_mixdown_test PRIVATE xboxrecomp)
enable_testing()
# Registered per arm, on purpose. apu_mix_mode (apu_mix.c) caches its
# getenv in a static, so one process can only ever exercise one arm --
# and an arm that cannot fail is not a test. The two arm is the negative
# control for routed; the hakux arm (v34 default) must show bins are not
# summed and the voice-once mix is the output.
# The expectation is RECOMP_-prefixed so a Proton runner that forwards
# only RECOMP_* variables into the prefix passes it on.
add_test(NAME apu_mixdown_routed COMMAND apu_mixdown_test)
set_tests_properties(apu_mixdown_routed PROPERTIES
                     ENVIRONMENT "RECOMP_APU_MIXDOWN=routed;RECOMP_TEST_MIXDOWN_EXPECT=routed")
add_test(NAME apu_mixdown_two_bins COMMAND apu_mixdown_test)
set_tests_properties(apu_mixdown_two_bins PROPERTIES
                     ENVIRONMENT "RECOMP_APU_MIXDOWN_ALL=0;RECOMP_TEST_MIXDOWN_EXPECT=two")
add_test(NAME apu_mixdown_hakux COMMAND apu_mixdown_test)
set_tests_properties(apu_mixdown_hakux PROPERTIES
                     ENVIRONMENT "RECOMP_APU_MIXDOWN=;RECOMP_APU_MIXDOWN_ALL=;RECOMP_TEST_MIXDOWN_EXPECT=hakux")
