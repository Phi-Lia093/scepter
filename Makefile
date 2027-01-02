# ============================================================================
# Scepter i386/i686 hobby OS -- Make + shell build system
#
# The build has no CMake or Python dependency.  Clang/LLD produce the kernel,
# boot loader and musl userland; GNU make owns dependency tracking; the scripts
# under tools/ build musl, BusyBox, initramfs and the bootable disk image.
#
# Common targets:
#   make                 build everything and scepter.img
#   make kernel          kernel + boot/kernel.elf
#   make bootloader      build/boot/stage1.bin, stage2.bin
#   make musl            build-musl/sysroot
#   make busybox         build/busybox-root/busybox + build/busybox.links
#   make userland        BusyBox + init/login/su/sudo/testmod
#   make initramfs       build/initramfs.cpio.gz
#   make parts           build/parts/{mbr,bootpart,rootpart,...}
#   make swap            build/swapdisk.img
#   make assemble        assemble scepter.img from existing build/parts only
#   make image           parts + assemble
#   make run             build + run image + attach swap + start QEMU
#   make run HEADLESS=1 TIMEOUT=15
#   make clean           remove generated build outputs
# ============================================================================

SHELL := /bin/bash
.SHELLFLAGS := -eu -o pipefail -c
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD ?= $(ROOT)/build
MUSL_BUILD ?= $(ROOT)/build-musl
SYSROOT := $(MUSL_BUILD)/sysroot
IMAGE ?= $(ROOT)/scepter.img
PARTS_DIR ?= $(BUILD)/parts
SWAP_DISK ?= $(BUILD)/swapdisk.img
JOBS ?= $(shell nproc 2>/dev/null || printf 4)

# ---------------------------------------------------------------------------
# P0 configuration scaffolding (architecture / SMP / preemption)
#
# Defaults intentionally preserve the current single-CPU, non-preemptible
# kernel.  The non-default values are reserved for the staged SMP/preempt
# implementation (see docs/smp-preempt-audit.md); until the owning Part lands
# they fail early instead of silently building a different kernel than asked.
# QEMU test-topology variables are separate from build configuration:
#   make run SMP=2            (convenience passed to tools/run.sh)
#   make run QEMU_SMP=2 MACHINE=pc
# ---------------------------------------------------------------------------
ARCH ?= ia32
CONFIG_SMP ?= 0
CONFIG_NR_CPUS ?= 8
CONFIG_PREEMPT ?= none
CONFIG_DEBUG_LOCKS ?= 0
CONFIG_SMP_BRINGUP_BKL ?= 0
QEMU_SMP ?= 1
MACHINE ?=
QEMU_EXTRA_ARGS ?=

ifeq ($(CONFIG_PREEMPT),off)
override CONFIG_PREEMPT := none
endif

ifneq ($(ARCH),ia32)
$(error unsupported ARCH='$(ARCH)': only ia32 is implemented (P1 will add arch/ia32))
endif
ifneq ($(filter $(CONFIG_SMP),0 1),$(CONFIG_SMP))
$(error CONFIG_SMP must be 0 or 1, got '$(CONFIG_SMP)')
endif
ifneq ($(CONFIG_SMP),0)
$(error CONFIG_SMP=1 is reserved for P5/P6 (per-CPU/AP bring-up); default is 0)
endif
ifneq ($(filter $(CONFIG_NR_CPUS),1 2 3 4 8 16 32),$(CONFIG_NR_CPUS))
$(error unsupported CONFIG_NR_CPUS='$(CONFIG_NR_CPUS)' (allowed: 1 2 3 4 8 16 32))
endif
ifneq ($(CONFIG_PREEMPT),none)
$(error CONFIG_PREEMPT='$(CONFIG_PREEMPT)' is reserved for P4; default is none)
endif
ifneq ($(filter $(CONFIG_DEBUG_LOCKS),0 1),$(CONFIG_DEBUG_LOCKS))
$(error CONFIG_DEBUG_LOCKS must be 0 or 1, got '$(CONFIG_DEBUG_LOCKS)')
endif
ifneq ($(CONFIG_DEBUG_LOCKS),0)
$(error CONFIG_DEBUG_LOCKS=1 requires the P2 lock primitives/lockdep implementation)
endif
ifneq ($(filter $(CONFIG_SMP_BRINGUP_BKL),0 1),$(CONFIG_SMP_BRINGUP_BKL))
$(error CONFIG_SMP_BRINGUP_BKL must be 0 or 1, got '$(CONFIG_SMP_BRINGUP_BKL)')
endif
ifneq ($(CONFIG_SMP_BRINGUP_BKL),0)
$(error CONFIG_SMP_BRINGUP_BKL=1 requires P7 bring-up lock implementation)
endif
ifneq ($(filter $(QEMU_SMP),1 2 3 4 8),$(QEMU_SMP))
$(error QEMU_SMP must be 1, 2, 3, 4 or 8, got '$(QEMU_SMP)')
endif
# Convenience used by the run targets: "make run SMP=2" maps to QEMU -smp 2.
# The build configuration stays in CONFIG_SMP (0 until P5/P6).
RUN_SMP := $(if $(SMP),$(SMP),$(QEMU_SMP))

CONFIG_DEFINES := -DCONFIG_ARCH_IA32=1 -DCONFIG_SMP=$(CONFIG_SMP) \
	-DCONFIG_NR_CPUS=$(CONFIG_NR_CPUS) -DCONFIG_PREEMPT_NONE=1 \
	-DCONFIG_DEBUG_LOCKS=$(CONFIG_DEBUG_LOCKS) \
	-DCONFIG_SMP_BRINGUP_BKL=$(CONFIG_SMP_BRINGUP_BKL)

config:
	@printf 'ARCH=%s\n' '$(ARCH)'
	@printf 'ARCH_DIR=%s\n' '$(ARCH_DIR)'
	@printf 'CONFIG_SMP=%s\n' '$(CONFIG_SMP)'
	@printf 'CONFIG_NR_CPUS=%s\n' '$(CONFIG_NR_CPUS)'
	@printf 'CONFIG_PREEMPT=%s\n' '$(CONFIG_PREEMPT)'
	@printf 'CONFIG_DEBUG_LOCKS=%s\n' '$(CONFIG_DEBUG_LOCKS)'
	@printf 'CONFIG_SMP_BRINGUP_BKL=%s\n' '$(CONFIG_SMP_BRINGUP_BKL)'
	@printf 'QEMU_SMP=%s\n' '$(QEMU_SMP)'
	@printf 'MACHINE=%s\n' '$(MACHINE)'

# Tool overrides use the same SCEPTER_* names as the old driver.  CLANG/LLD/
# OBJDUMP/NM/HOSTCC/LLVM_AR/LLVM_RANLIB/QEMU are Make variables and may also be
# supplied in the environment.
ifeq ($(origin CLANG), undefined)
CLANG := $(or $(SCEPTER_CLANG),$(shell command -v clang 2>/dev/null || command -v clang-22 2>/dev/null || command -v clang-21 2>/dev/null || command -v clang-20 2>/dev/null || command -v clang-19 2>/dev/null),clang)
endif
ifeq ($(origin LLD), undefined)
LLD := $(or $(SCEPTER_LLD),$(shell command -v ld.lld 2>/dev/null),ld.lld)
endif
ifeq ($(origin OBJDUMP), undefined)
OBJDUMP := $(or $(SCEPTER_OBJDUMP),$(shell command -v llvm-objdump 2>/dev/null),llvm-objdump)
endif
ifeq ($(origin NM), undefined)
NM := $(or $(SCEPTER_NM),$(shell command -v llvm-nm 2>/dev/null),llvm-nm)
endif
LLVM_AR ?= $(or $(SCEPTER_AR),llvm-ar)
LLVM_RANLIB ?= $(or $(SCEPTER_RANLIB),llvm-ranlib)
HOSTCC ?= gcc
QEMU ?= $(or $(SCEPTER_QEMU),$(shell command -v qemu-system-i386 2>/dev/null),qemu-system-i386)

# ---------------------------------------------------------------------------
# Tool availability check (runs only when a real build starts)
# ---------------------------------------------------------------------------
check-tools:
	@for t in "$(CLANG)" "$(LLD)" "$(OBJDUMP)" "$(NM)" "$(LLVM_AR)" "$(LLVM_RANLIB)" "$(HOSTCC)" make; do \
		command -v "$$t" >/dev/null 2>&1 || { echo "error: required tool not found: $$t" >&2; exit 1; }; \
	done

# ---------------------------------------------------------------------------
# Kernels
# ---------------------------------------------------------------------------
# P1: architecture implementation lives under arch/$(ARCH).  Compatibility
# header names (cpu.h, paging.h, irq.h, ...) are resolved from the arch
# include overlay before the generic include/ directory.
ARCH_DIR := $(ROOT)/arch/$(ARCH)
ARCH_SRC_DIR := arch/$(ARCH)
ARCH_KERNEL_SOURCES := $(wildcard $(ARCH_SRC_DIR)/boot/*.s \
	$(ARCH_SRC_DIR)/cpu/*.c $(ARCH_SRC_DIR)/cpu/*.s \
	$(ARCH_SRC_DIR)/entry/*.c $(ARCH_SRC_DIR)/entry/*.s \
	$(ARCH_SRC_DIR)/fpu/*.c $(ARCH_SRC_DIR)/irq/*.c $(ARCH_SRC_DIR)/mm/*.c \
	$(ARCH_SRC_DIR)/time/*.c $(ARCH_SRC_DIR)/acpi/*.c $(ARCH_SRC_DIR)/syscall/*.c)
KERNEL_SOURCES := $(ARCH_KERNEL_SOURCES) $(wildcard kernel/*.c kernel/*.s mm/*.c lib/*.c \
	driver/*/*.c fs/*.c fs/ext2/*.c fs/minix3/*.c fs/fat/*.c \
	fs/iso9660/*.c fs/bootvol/*.c net/*.c)
KERNEL_C_SOURCES := $(filter %.c,$(KERNEL_SOURCES))
KERNEL_S_SOURCES := $(filter %.s,$(KERNEL_SOURCES))
KERNEL_C_OBJS := $(patsubst %.c,$(BUILD)/kernel/obj/%.o,$(KERNEL_C_SOURCES))
KERNEL_S_OBJS := $(patsubst %.s,$(BUILD)/kernel/obj/%.o,$(KERNEL_S_SOURCES))
KERNEL_OBJS := $(KERNEL_C_OBJS) $(KERNEL_S_OBJS)
KALLSYMS_C := $(BUILD)/kallsyms_data.c
KALLSYMS_OBJ := $(BUILD)/kernel/obj/kallsyms_data.o
KALLSYMS_EMPTY_OBJ := $(BUILD)/kernel/obj/kallsyms_empty.o
KERNEL_NOSYM_ELF := $(BUILD)/kernel/kernel.nosym.elf
KERNEL_ELF := $(BUILD)/kernel/kernel.elf
PUBLISHED_KERNEL := $(ROOT)/boot/kernel.elf

KERNEL_CFLAGS := --target=i386-unknown-none-elf -m32 -march=i386 -O2 \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
	-fno-common -mno-red-zone \
	-fno-asynchronous-unwind-tables \
	-mno-80387 -mno-mmx -mno-sse -mno-sse2 -mgeneral-regs-only -fno-tree-vectorize \
	-fno-omit-frame-pointer -fstack-protector-strong -mstack-protector-guard=global \
	-Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
	-Wno-unused-command-line-argument \
	$(CONFIG_DEFINES) \
	-I$(ARCH_DIR)/include -I$(ROOT)/include -I$(ROOT)/kernel
KERNEL_ASFLAGS := --target=i386-unknown-none-elf -m32 -march=i386 \
	-Wno-unused-command-line-argument -I$(ARCH_DIR)/include
KERNEL_LDFLAGS := --target=i386-unknown-none-elf -m32 \
	-nostdlib -static -no-pie -fuse-ld=lld \
	-T $(ARCH_DIR)/linker.ld -Wl,--gc-sections

$(BUILD)/kernel/obj/%.o: %.c
	@mkdir -p "$(@D)"
	$(CLANG) $(KERNEL_CFLAGS) -MMD -MP -c "$<" -o "$@"

$(BUILD)/kernel/obj/%.o: %.s
	@mkdir -p "$(@D)"
	$(CLANG) $(KERNEL_ASFLAGS) -c "$<" -o "$@"

# Link a table-less kernel first, derive the exported-symbol table from it,
# then link the shipped kernel with the generated object.  This is a true
# dependency chain (unlike a post-link generation step) and contains no
# makefile cycles.
$(KALLSYMS_EMPTY_OBJ): $(ROOT)/tools/empty_kallsyms.c
	@mkdir -p "$(@D)"
	$(CLANG) $(KERNEL_CFLAGS) -MMD -MP -c "$<" -o "$@"

$(KERNEL_NOSYM_ELF): $(KERNEL_OBJS) $(KALLSYMS_EMPTY_OBJ) $(ARCH_DIR)/linker.ld | check-tools
	@mkdir -p "$(@D)"
	$(CLANG) $(KERNEL_LDFLAGS) $(KERNEL_OBJS) $(KALLSYMS_EMPTY_OBJ) -o "$@"

$(KALLSYMS_C): $(KERNEL_NOSYM_ELF) $(ROOT)/tools/gen_kallsyms.sh $(ROOT)/tools/lib.sh
	NM="$(NM)" bash $(ROOT)/tools/gen_kallsyms.sh "$(KERNEL_NOSYM_ELF)" "$@"

$(KALLSYMS_OBJ): $(KALLSYMS_C)
	@mkdir -p "$(@D)"
	$(CLANG) $(KERNEL_CFLAGS) -MMD -MP -c "$<" -o "$@"

$(KERNEL_ELF): $(KERNEL_OBJS) $(KALLSYMS_OBJ) $(ARCH_DIR)/linker.ld
	@mkdir -p "$(@D)"
	$(CLANG) $(KERNEL_LDFLAGS) -Wl,-Map=$(BUILD)/kernel.map \
		$(KERNEL_OBJS) $(KALLSYMS_OBJ) -o "$@"

$(PUBLISHED_KERNEL): $(KERNEL_ELF) $(ROOT)/tools/check_kernel_isa.sh
	cp -f "$(KERNEL_ELF)" "$@"
	bash $(ROOT)/tools/check_kernel_isa.sh "$@" "$(OBJDUMP)"

kernel: $(PUBLISHED_KERNEL)

-include $(KERNEL_C_OBJS:.o=.d) $(KALLSYMS_OBJ:.o=.d) $(KALLSYMS_EMPTY_OBJ:.o=.d)

# ---------------------------------------------------------------------------
# Boot loader
# ---------------------------------------------------------------------------
BOOT_DIR := $(ARCH_DIR)/boot
STAGE1_BIN := $(BUILD)/boot/stage1.bin
STAGE2_BIN := $(BUILD)/boot/stage2.bin
STAGE1_EXTRA_FLAGS := $(if $(filter 1 ON on YES yes true TRUE,$(FORCE_STAGE1_CHS)),-DSTAGE1_FORCE_CHS)
STAGE1_CFLAGS := --target=i386-unknown-none-elf -m32 -march=i386 \
	$(STAGE1_EXTRA_FLAGS) -Wno-unused-command-line-argument
STAGE2_CFLAGS := --target=i386-unknown-none-elf -m16 -march=i386 \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
	-fno-common -fno-asynchronous-unwind-tables -fno-unwind-tables \
	-mno-sse -mno-sse2 -mno-mmx -mno-80387 -O2 -Wall -Wextra \
	-Wno-unused-parameter -Wno-unused-command-line-argument -I$(ROOT)/include

$(BUILD)/boot/stage1.o: $(BOOT_DIR)/stage1.S
	@mkdir -p "$(@D)"
	$(CLANG) $(STAGE1_CFLAGS) -c "$<" -o "$@"

$(STAGE1_BIN): $(BUILD)/boot/stage1.o $(BOOT_DIR)/stage1.ld
	@mkdir -p "$(@D)"
	$(LLD) -m elf_i386 -T $(BOOT_DIR)/stage1.ld --oformat=binary "$<" -o "$@"

$(BUILD)/boot/stage2_c.o: $(BOOT_DIR)/stage2.c
	@mkdir -p "$(@D)"
	$(CLANG) $(STAGE2_CFLAGS) -c "$<" -o "$@"

$(BUILD)/boot/stage2_S.o: $(BOOT_DIR)/stage2.S
	@mkdir -p "$(@D)"
	$(CLANG) --target=i386-unknown-none-elf -m16 -march=i386 \
		-Wno-unused-command-line-argument -c "$<" -o "$@"

$(STAGE2_BIN): $(BUILD)/boot/stage2_S.o $(BUILD)/boot/stage2_c.o $(BOOT_DIR)/stage2.ld
	@mkdir -p "$(@D)"
	$(LLD) -m elf_i386 -T $(BOOT_DIR)/stage2.ld --oformat=binary \
		$(BUILD)/boot/stage2_S.o $(BUILD)/boot/stage2_c.o -o "$@"

stage1: $(STAGE1_BIN)
stage2: $(STAGE2_BIN)
bootloader: $(STAGE1_BIN) $(STAGE2_BIN)

# ---------------------------------------------------------------------------
# musl sysroot
# ---------------------------------------------------------------------------
MUSL_STAMP := $(MUSL_BUILD)/.scepter-built
MUSL_SOURCE_FILES := $(shell find $(ROOT)/third_party/musl -type f -not -path '*/.git/*' -print 2>/dev/null)

$(MUSL_STAMP): $(MUSL_SOURCE_FILES) $(ROOT)/runtime/compiler_rt.c \
	$(ROOT)/tools/build_musl.sh $(ROOT)/tools/lib.sh | check-tools
	env CLANG="$(CLANG)" LLVM_AR="$(LLVM_AR)" LLVM_RANLIB="$(LLVM_RANLIB)" \
		HOSTCC="$(HOSTCC)" JOBS="$(JOBS)" bash $(ROOT)/tools/build_musl.sh

musl: $(MUSL_STAMP)

# ---------------------------------------------------------------------------
# BusyBox and Scepter-specific userland
# ---------------------------------------------------------------------------
BUSYBOX_BIN := $(BUILD)/busybox-root/busybox
BUSYBOX_LINKS := $(BUILD)/busybox.links
BUSYBOX_SOURCE_FILES := $(shell find $(ROOT)/third_party/busybox -type f -not -path '*/.git/*' -print 2>/dev/null)
UAPI_SOURCE_FILES := $(shell find $(ROOT)/third_party/linux-uapi -type f -print 2>/dev/null)
BUSYBOX_DEPS := $(BUSYBOX_SOURCE_FILES) $(UAPI_SOURCE_FILES) \
	$(ROOT)/tools/busybox.config $(ROOT)/tools/build_busybox.sh \
	$(ROOT)/tools/lib.sh $(MUSL_STAMP)

# GNU make >= 4.3 grouped targets: one recipe produces both files.
$(BUSYBOX_BIN) $(BUSYBOX_LINKS) &: $(BUSYBOX_DEPS) | check-tools
	env CLANG="$(CLANG)" HOSTCC="$(HOSTCC)" JOBS="$(JOBS)" \
		bash $(ROOT)/tools/build_busybox.sh

busybox: $(BUSYBOX_BIN) $(BUSYBOX_LINKS)

USERLAND_STAMP := $(BUILD)/userland.stamp
USERLAND_SOURCES := $(wildcard $(ROOT)/userland/*.c $(ROOT)/userland/*.h)

$(USERLAND_STAMP): $(MUSL_STAMP) $(BUSYBOX_BIN) $(BUSYBOX_LINKS) \
	$(USERLAND_SOURCES) $(ROOT)/tools/build_userland.sh \
	$(ROOT)/tools/mkusers.sh $(ROOT)/tools/lib.sh | check-tools
	env CLANG="$(CLANG)" bash $(ROOT)/tools/build_userland.sh
	touch "$@"

userland: $(USERLAND_STAMP)

# ---------------------------------------------------------------------------
# Test kernel modules
# ---------------------------------------------------------------------------
KMOD_SOURCES := $(wildcard $(ROOT)/tests/*.c)

kmods: $(KMOD_SOURCES) $(ROOT)/tools/build_kmods.sh $(ROOT)/tools/lib.sh | check-tools
	env CLANG="$(CLANG)" LLD="$(LLD)" bash $(ROOT)/tools/build_kmods.sh

# ---------------------------------------------------------------------------
# Initramfs
# ---------------------------------------------------------------------------
INITRAMFS_OUT := $(BUILD)/initramfs.cpio.gz
INITRAMFS_CONFIG ?= chroot=yes
INCLUDE_MODULES ?= 0

initramfs: $(USERLAND_STAMP) $(BUSYBOX_LINKS) | check-tools
	env CLANG="$(CLANG)" bash $(ROOT)/tools/build_initramfs.sh \
		--root $(BUILD)/musl-root --output "$(INITRAMFS_OUT)" \
		--config "$(INITRAMFS_CONFIG)" \
		$(if $(filter 1,$(NO_SWAP)),,--swap) \
		$(if $(filter 1,$(INCLUDE_MODULES)),--with-modules,--no-modules)

# ---------------------------------------------------------------------------
# Disk pieces and assembly
# ---------------------------------------------------------------------------
BOOT_FLAGS := $(shell echo $$(( $(if $(filter 1,$(FORCE_CHS)),1,0) + $(if $(filter 1,$(FORCE_E820)),2,0) + $(if $(filter 1,$(FRESH)),4,0) )))

PARTS_DEPS := $(PUBLISHED_KERNEL) $(STAGE1_BIN) $(STAGE2_BIN) \
	$(USERLAND_STAMP) $(BUSYBOX_LINKS)
ifneq ($(strip $(INITRAMFS)),)
PARTS_DEPS += $(INITRAMFS)
endif

parts: $(PARTS_DEPS) | check-tools
	env KERNEL="$(PUBLISHED_KERNEL)" STAGE1="$(STAGE1_BIN)" STAGE2="$(STAGE2_BIN)" \
		USERLAND_ROOT="$(BUILD)/musl-root" BUSYBOX_LINKS="$(BUSYBOX_LINKS)" \
		PARTS_DIR="$(PARTS_DIR)" CMDLINE="$(CMDLINE)" \
		INITRAMFS="$(INITRAMFS)" BOOT_FLAGS="$(BOOT_FLAGS)" \
		bash $(ROOT)/tools/mk_parts.sh

# Deliberately no parts dependency: this target assembles whatever is already
# in build/parts.  Use 'make parts' (or 'make image') to regenerate the pieces.
assemble:
	bash $(ROOT)/tools/assemble_image.sh "$(IMAGE)" "$(PARTS_DIR)"

image: parts
	bash $(ROOT)/tools/assemble_image.sh "$(IMAGE)" "$(PARTS_DIR)"

$(IMAGE): image

$(SWAP_DISK): $(ROOT)/tools/mk_swap.sh $(ROOT)/tools/lib.sh
	bash $(ROOT)/tools/mk_swap.sh "$@"

swap: $(SWAP_DISK)

check-image: image
	bash $(ROOT)/tools/validate_image.sh "$(IMAGE)"

validate: check-image

# ---------------------------------------------------------------------------
# Run
# ---------------------------------------------------------------------------
ifeq ($(NO_BUILD),1)
RUN_DEPS :=
else
RUN_DEPS := kernel bootloader musl userland kmods swap
ifneq ($(strip $(INITRAMFS)),)
RUN_DEPS += $(INITRAMFS)
else
RUN_DEPS += initramfs
endif
endif

run: $(RUN_DEPS)
	env HEADLESS="$(HEADLESS)" TIMEOUT="$(TIMEOUT)" GDB="$(GDB)" \
		NO_BUILD="$(NO_BUILD)" NO_SWAP="$(NO_SWAP)" \
		SERIAL_CONSOLE="$(SERIAL_CONSOLE)" CMDLINE="$(CMDLINE)" \
		INITRAMFS="$(INITRAMFS)" FORCE_CHS="$(FORCE_CHS)" \
		FORCE_E820="$(FORCE_E820)" FRESH="$(FRESH)" \
		SMP="$(RUN_SMP)" MACHINE="$(MACHINE)" \
		QEMU_EXTRA_ARGS="$(QEMU_EXTRA_ARGS)" \
		QEMU="$(QEMU)" MAKE="$(MAKE)" bash $(ROOT)/tools/run.sh

run-headless:
	$(MAKE) run HEADLESS=1 TIMEOUT=$(if $(TIMEOUT),$(TIMEOUT),15) \
		CMDLINE="$(CMDLINE)" INITRAMFS="$(INITRAMFS)" NO_SWAP="$(NO_SWAP)" \
		GDB="$(GDB)" NO_BUILD="$(NO_BUILD)" FORCE_CHS="$(FORCE_CHS)" \
		FORCE_E820="$(FORCE_E820)" SERIAL_CONSOLE="$(SERIAL_CONSOLE)" \
		SMP="$(RUN_SMP)" QEMU_SMP="$(QEMU_SMP)" MACHINE="$(MACHINE)" \
		QEMU_EXTRA_ARGS="$(QEMU_EXTRA_ARGS)"

# ---------------------------------------------------------------------------
# Kernel test matrix
# ---------------------------------------------------------------------------
ifeq ($(NO_BUILD),1)
MATRIX_DEPS :=
else
MATRIX_DEPS := kernel bootloader musl userland kmods swap
endif

matrix: $(MATRIX_DEPS)
	env QEMU="$(QEMU)" TIMEOUT="$(if $(TIMEOUT),$(TIMEOUT),25)" \
		NO_BUILD="$(NO_BUILD)" MODELS="$(MODELS)" \
		bash $(ROOT)/tools/run_matrix.sh

# ---------------------------------------------------------------------------
# Aggregate and housekeeping targets
# ---------------------------------------------------------------------------
all: kernel bootloader musl userland kmods image

build: all

clean:
	rm -rf "$(BUILD)" "$(MUSL_BUILD)" "$(IMAGE)" "$(ROOT)/boot/kernel.elf"
	@printf '[scepter] cleaned %s, %s, %s and boot/kernel.elf\n' \
		"$(BUILD)" "$(MUSL_BUILD)" "$(IMAGE)"

distclean: clean

help:
	@printf '%s\n' \
		'Scepter Make targets:' \
		'  all (default)     kernel, boot loader, musl, userland, kmods, scepter.img' \
		'  kernel            build/kernel/kernel.elf -> boot/kernel.elf' \
		'  bootloader        build/boot/stage1.bin and stage2.bin' \
		'  musl              build-musl/sysroot (i486 static + shared)' \
		'  busybox           build/busybox-root/busybox + build/busybox.links' \
		'  userland          BusyBox + init/login/su/sudo/testmod + /etc users' \
		'  kmods             kernel test modules from tests/*.c' \
		'  initramfs         build/initramfs.cpio.gz' \
		'  parts             build/parts MBR, bootfs and ext2 root' \
		'  swap              build/swapdisk.img (8 MiB, type 0x82)' \
		'  assemble          assemble scepter.img from existing build/parts' \
		'  image             parts + assemble' \
		'  run               build, image, swap and boot QEMU' \
		'  run HEADLESS=1 TIMEOUT=15   unattended QEMU run + serial tail' \
		'  matrix            boot 486/pentium/pentium3/qemu32/max test matrix' \
		'  config            print P0 architecture/SMP/preemption build config' \
		'  check-image       validate MBR, bootfs, BCB, kernel/initrd CRC, ext2' \
		'  clean             remove build/, build-musl/, boot/kernel.elf, scepter.img'

.PHONY: all build clean distclean help kernel bootloader stage1 stage2 musl \
	busybox userland kmods initramfs parts assemble image swap check-image \
	validate run run-headless matrix check-tools config
