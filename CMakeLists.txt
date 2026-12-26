# ============================================================================
# Scepter - i386/i686 hobby operating system
#
# Configure through tools/scepter.py, which locates Clang/LLD and passes:
#   -DCMAKE_TOOLCHAIN_FILE=cmake/i386-toolchain.cmake
#   -DSCEPTER_LLD=<path to ld.lld>
#
# Required CMake variables:
#   SCEPTER_LLD  - full path of ld.lld (used for raw stage1/stage2 binaries)
# ============================================================================
cmake_minimum_required(VERSION 3.22)
project(scepter LANGUAGES C ASM)

if(NOT SCEPTER_LLD)
    find_program(SCEPTER_LLD NAMES ld.lld lld)
endif()
if(NOT SCEPTER_LLD)
    message(FATAL_ERROR "ld.lld not found; pass -DSCEPTER_LLD=<path>")
endif()
message(STATUS "Scepter linker: ${SCEPTER_LLD}")

# Clang emits driver-only flags (dependency generation, -no-pie) for the
# integrated assembler and link steps; they are harmless, so keep the build
# output focused on real diagnostics.
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
                    -Wno-unused-command-line-argument)
add_link_options(-nostdlib -static -no-pie -fuse-ld=lld
                 -Wno-unused-command-line-argument)

add_subdirectory(kernel)
add_subdirectory(boot)
add_subdirectory(crt)
