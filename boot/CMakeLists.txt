# ============================================================================
# Scepter boot loader
#
#   stage1.bin  512-byte MBR sector, 16-bit real mode; loads stage2
#   stage2.bin  raw BCB + ELF32/initramfs loader, 16-bit unreal-mode code
#
# Both are raw binaries linked at their load addresses (0x7C00 / 0x7E00).
# The link scripts, rather than a linker emulation, define the layout.
# ============================================================================

set(BOOT_BINARY_DIR ${CMAKE_BINARY_DIR}/boot)
file(MAKE_DIRECTORY ${BOOT_BINARY_DIR})

set(STAGE1_BIN ${BOOT_BINARY_DIR}/stage1.bin)
set(STAGE2_BIN ${BOOT_BINARY_DIR}/stage2.bin)

set(BOOT_TARGET i386-unknown-none-elf)

# Test-only switch: build a stage 1 that skips the LBA read and exercises CHS.
option(SCEPTER_FORCE_STAGE1_CHS "Force stage 1 to use CHS disk reads" OFF)
if(SCEPTER_FORCE_STAGE1_CHS)
    set(STAGE1_EXTRA_FLAGS -DSTAGE1_FORCE_CHS)
else()
    set(STAGE1_EXTRA_FLAGS "")
endif()

# ---- stage 1 ----------------------------------------------------------------
add_custom_command(
    OUTPUT ${STAGE1_BIN}
    COMMAND ${CMAKE_C_COMPILER} --target=${BOOT_TARGET} -m32 ${STAGE1_EXTRA_FLAGS} -c
            ${CMAKE_CURRENT_SOURCE_DIR}/stage1.S -o ${BOOT_BINARY_DIR}/stage1.o
    COMMAND ${SCEPTER_LLD} -m elf_i386 -T ${CMAKE_CURRENT_SOURCE_DIR}/stage1.ld
            --oformat=binary ${BOOT_BINARY_DIR}/stage1.o -o ${STAGE1_BIN}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/stage1.S
            ${CMAKE_CURRENT_SOURCE_DIR}/stage1.ld
    COMMENT "Building boot stage1 (MBR)"
    VERBATIM
)

# ---- stage 2 ----------------------------------------------------------------
# stage2.S is 16-bit entry/unreal helpers; stage2.c is the raw BCB/ELF loader.
# -m16 emits 16-bit instructions with the 32-bit data model used by GCC's
# .code16gcc.  No SSE/x87/MMX and no PIC.
set(STAGE2_CFLAGS
    --target=${BOOT_TARGET} -m16 -march=i386
    -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie
    -fno-common -fno-asynchronous-unwind-tables -fno-unwind-tables
    -mno-sse -mno-sse2 -mno-mmx -mno-80387 -O2 -Wall -Wextra
    -Wno-unused-parameter -I${PROJECT_SOURCE_DIR}/include)

add_custom_command(
    OUTPUT ${STAGE2_BIN}
    COMMAND ${CMAKE_C_COMPILER} ${STAGE2_CFLAGS} -c
            ${CMAKE_CURRENT_SOURCE_DIR}/stage2.c -o ${BOOT_BINARY_DIR}/stage2_c.o
    COMMAND ${CMAKE_C_COMPILER} --target=${BOOT_TARGET} -m16 -march=i386
            -c ${CMAKE_CURRENT_SOURCE_DIR}/stage2.S -o ${BOOT_BINARY_DIR}/stage2_S.o
    COMMAND ${SCEPTER_LLD} -m elf_i386 -T ${CMAKE_CURRENT_SOURCE_DIR}/stage2.ld
            --oformat=binary ${BOOT_BINARY_DIR}/stage2_S.o
            ${BOOT_BINARY_DIR}/stage2_c.o -o ${STAGE2_BIN}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/stage2.c
            ${CMAKE_CURRENT_SOURCE_DIR}/stage2.S
            ${CMAKE_CURRENT_SOURCE_DIR}/stage2.ld
    COMMENT "Building boot stage2 (raw BCB + ELF32/initramfs loader)"
    VERBATIM
)

add_custom_target(bootloader ALL DEPENDS ${STAGE1_BIN} ${STAGE2_BIN})
