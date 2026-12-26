# Scepter i386 bare-metal toolchain (Clang/LLD, no hosted target, no libc).
#
# Used by tools/scepter.py:
#   cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/i386-toolchain.cmake
#
# The compiler paths are supplied on the command line by the Python driver
# (they are not assumed to be on PATH on Windows).

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR i386)

set(CMAKE_C_COMPILER_TARGET i386-unknown-none-elf)
set(CMAKE_ASM_COMPILER_TARGET i386-unknown-none-elf)

# We never link host test executables during compiler detection.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CMAKE_C_FLAGS_INIT "-m32 -march=i686 -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -fno-common -mno-red-zone")
set(CMAKE_ASM_FLAGS_INIT "-m32 -march=i686")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-nostdlib -static -no-pie -fuse-ld=lld")

set(CMAKE_C_COMPILER_WORKS TRUE)
set(CMAKE_ASM_COMPILER_WORKS TRUE)
