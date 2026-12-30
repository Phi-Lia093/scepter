# ============================================================================
# Scepter i386 kernel
#
# The ELF is linked at 0xC0100000 (physical load address 0x00100000).  After
# a successful build it is copied to <project>/boot/kernel.elf, the path the
# disk image builder (and therefore the boot loader) uses.
# ============================================================================

file(GLOB KERNEL_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/*.s
    ${PROJECT_SOURCE_DIR}/mm/*.c
    ${PROJECT_SOURCE_DIR}/lib/*.c
    ${PROJECT_SOURCE_DIR}/driver/*/*.c
    ${PROJECT_SOURCE_DIR}/fs/*.c
    ${PROJECT_SOURCE_DIR}/fs/ext2/*.c
    ${PROJECT_SOURCE_DIR}/fs/minix3/*.c
    ${PROJECT_SOURCE_DIR}/fs/fat/*.c
    ${PROJECT_SOURCE_DIR}/fs/iso9660/*.c
    ${PROJECT_SOURCE_DIR}/fs/bootvol/*.c
    ${PROJECT_SOURCE_DIR}/net/*.c
)

# KALLSYMS: generate the exported-symbol table from the linked kernel ELF.
# On the very first configure the ELF may not exist yet; generate an empty
# table, then refresh it after each successful link so modules can resolve
# the current kernel symbols.
set(KALLSYMS_C "${CMAKE_BINARY_DIR}/kallsyms_data.c")
if(EXISTS "${CMAKE_BINARY_DIR}/kernel/kernel.elf")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env
        python "${PROJECT_SOURCE_DIR}/tools/gen_kallsyms_elf.py"
        "${CMAKE_BINARY_DIR}/kernel/kernel.elf" "${KALLSYMS_C}")
else()
    file(WRITE "${KALLSYMS_C}"
        "/* KALLSYMS table (empty until the first kernel link) */\n"
        "#include \"kernel/kallsyms.h\"\n"
        "size_t kallsyms_count(void) { return 0; }\n"
        "int kallsyms_at(size_t i, const char **name, uintptr_t *addr)\n"
        "{ (void)i; (void)name; (void)addr; return 0; }\n"
        "uintptr_t kallsyms_lookup(const char *name)\n"
        "{ (void)name; return 0; }\n")
endif()

add_executable(kernel ${KERNEL_SOURCES} ${KALLSYMS_C})
set_target_properties(kernel PROPERTIES
    OUTPUT_NAME kernel
    SUFFIX ".elf"
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/kernel
    LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/linker.ld
)

target_include_directories(kernel PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/kernel
)

target_compile_options(kernel PRIVATE
    -O2
    -fno-asynchronous-unwind-tables
    # The kernel itself must not use floating point or SIMD: it has to boot
    # on 486SX-class machines with no x87.  User x87/FXSR state is handled by
    # kernel/fpu.c with explicit save/restore instructions.
    -mno-80387 -mno-mmx -mno-sse -mno-sse2
    -mgeneral-regs-only -fno-tree-vectorize
    # Diagnostics and hardening: reliable EBP stack traces, stack protector
    # with a global canary (no TLS/GS setup needed).
    -fno-omit-frame-pointer
    -fstack-protector-strong
    -mstack-protector-guard=global
)

target_link_options(kernel PRIVATE
    -T ${CMAKE_CURRENT_SOURCE_DIR}/linker.ld
    -Wl,--gc-sections
    -Wl,-Map=${CMAKE_BINARY_DIR}/kernel.map
)

# The boot loader reads <project>/boot/kernel.elf, so publish every build.
add_custom_command(TARGET kernel POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROJECT_SOURCE_DIR}/boot
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:kernel>
            ${PROJECT_SOURCE_DIR}/boot/kernel.elf
    COMMAND ${CMAKE_COMMAND} -E env python
            ${PROJECT_SOURCE_DIR}/tools/gen_kallsyms_elf.py
            $<TARGET_FILE:kernel> ${KALLSYMS_C}
    COMMENT "Publishing boot/kernel.elf and refreshing kallsyms_data.c"
    VERBATIM
)
