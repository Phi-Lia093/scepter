# ============================================================================
# Scepter i386 userspace: static libc + coreutils (ELF32 ET_EXEC)
#
# Output tree consumed by tools/mkimage.py:
#   ${CMAKE_BINARY_DIR}/crt/root/init
#   ${CMAKE_BINARY_DIR}/crt/root/bin/<coreutil>
# ============================================================================

set(CRT_ROOT ${CMAKE_BINARY_DIR}/crt/root)
set(CRT_LD ${CMAKE_CURRENT_SOURCE_DIR}/linker.ld)

# Same sources as the former Makefile.  NOTE: libc/stdio/printf.c is a legacy
# duplicate of printf() in vsnprintf.c and is intentionally not compiled.
set(CRT_LIBC_SOURCES
    libc/stdio/putchar.c
    libc/stdio/puts.c
    libc/stdio/vsnprintf.c
    libc/stdio/stdio_extra.c
    libc/string/strlen.c
    libc/string/strcmp.c
    libc/string/strcpy.c
    libc/string/memset.c
    libc/string/memcpy.c
    libc/string/string_extra.c
    libc/string/string_more.c
    libc/stdlib/atoi.c
    libc/stdlib/malloc.c
    libc/stdlib/stdlib_extra.c
    libc/stdlib/environ.c
    libc/ctype/isdigit.c
    libc/ctype/isalpha.c
    libc/ctype/isspace.c
    libc/errno.c
    libc/dirent.c
    libc/time/time.c
    libc/process/exec.c
    libc/process/getopt.c
    libc/misc.c
    libc/compiler_rt.c
    syscall.c
)
list(TRANSFORM CRT_LIBC_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)

add_library(crt_libc STATIC ${CRT_LIBC_SOURCES})
target_include_directories(crt_libc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(crt_libc PRIVATE -O2 -fno-asynchronous-unwind-tables)

# crt0 is linked into every program (not archived).
add_library(crt0 OBJECT libc/crt0.s)
target_include_directories(crt0 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(COREUTILS
    sh ls cat echo mkdir rm rmdir mv cp pwd clear uname
    sleep env true false seq which head tail wc tee date
    uptime free ps stat cmp beep
    touch ln chmod chown readlink basename dirname test
    printf yes sort uniq grep find cut tr dd df du od strings cksum xargs file
    kill killall time hostname whoami id reboot poweroff halt
    mount umount top watch stty dmesg ifconfig ping
)

function(scepter_add_userprog name source outdir outname)
    # Coreutils are built as targets named user_<name> and written to
    # <outdir>/<outname>.  The "[" utility's source is called lbracket.c so
    # CMake never has to parse a literal "[" path; its output name is "[".
    set(_target "user_${name}")
    add_executable("${_target}" "${source}" $<TARGET_OBJECTS:crt0>)
    target_link_libraries("${_target}" PRIVATE crt_libc)
    target_include_directories("${_target}" PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options("${_target}" PRIVATE -O2 -fno-asynchronous-unwind-tables)
    target_link_options("${_target}" PRIVATE
        -T ${CRT_LD}
        -Wl,--gc-sections
        -Wl,-z,norelro
    )
    set_target_properties("${_target}" PROPERTIES
        OUTPUT_NAME "${outname}"
        SUFFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${outdir}"
    )
endfunction()

scepter_add_userprog(init coreutil/init.c ${CRT_ROOT} init)

foreach(name IN LISTS COREUTILS)
    scepter_add_userprog(${name} coreutil/${name}.c ${CRT_ROOT}/bin ${name})
endforeach()

# coreutil/lbracket.c is installed as /bin/[.
scepter_add_userprog(lbracket coreutil/lbracket.c ${CRT_ROOT}/bin "[")
