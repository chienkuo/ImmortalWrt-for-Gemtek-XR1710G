/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Deterministic bare-metal linker script for the Airoha AN758x RV32IMAC
 * OpenNPU microkernel.  Code/rodata/data/bss/stacks are linked in the
 * reserved DDR firmware window at 0x84000000 (matching silicon boot via
 * CR_NPU_MIB10/11).  The loadable .shared_dsram section is the first 16 KiB
 * of the 64 KiB shared DSRAM (0x1e900000) and becomes npu_data.bin.  The
 * M2U packet-copy pool is NOLOAD at 0x1e904000.
 */
OUTPUT_ARCH("riscv")
ENTRY(_npu_boot_entry)

MEMORY
{
    NPU_CODE      (rwx) : ORIGIN = 0x84000000, LENGTH = 384K
    NPU_MAIN_SRAM (rw)  : ORIGIN = 0x3e800000, LENGTH = 480K
    NPU_L2C_SRAM  (rw)  : ORIGIN = 0x3e880000, LENGTH = 256K
    SHARED_DSRAM  (rw)  : ORIGIN = 0x3e900000, LENGTH = 32K
}

__stack_size_per_hart = 4096;
__max_harts = 8;

SECTIONS
{
    .text.boot 0x84000000 : {
        KEEP(*(.text.boot))
    } > NPU_CODE

    .text.hot : ALIGN(64) {
        *(.text.hot .text.hot.*)
    } > NPU_CODE

    .text : ALIGN(16) {
        *(.text .text.*)
    } > NPU_CODE

    .rodata : ALIGN(16) {
        *(.rodata .rodata.* .srodata .srodata.*)
    } > NPU_CODE

    .npu_apps : ALIGN(4) {
        __npu_apps_start = .;
        KEEP(*(.npu_apps))
        __npu_apps_end = .;
    } > NPU_CODE

    .npu_wfo_backends : ALIGN(4) {
        __npu_wfo_backends_start = .;
        KEEP(*(.npu_wfo_backends))
        __npu_wfo_backends_end = .;
    } > NPU_CODE

    .data : ALIGN(64) {
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.* .data .data.*)
    } > NPU_CODE

    .bss (NOLOAD) : ALIGN(64) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        . = ALIGN(64);
        __bss_end = .;
    } > NPU_CODE

    .stacks (NOLOAD) : ALIGN(64) {
        __stacks_bottom = .;
        . = . + (__stack_size_per_hart * __max_harts);
        __stacks_top = .;
    } > NPU_CODE

    .shared_dsram : ALIGN(64) {
        __shared_dsram_start = .;
        KEEP(*(.shared_dsram .shared_dsram.*))
        __shared_dsram_end = .;
    } > SHARED_DSRAM

    .shared_pool (NOLOAD) : ALIGN(64) {
        __shared_pool_start = .;
        . = . + 0x6400;                 /* 16 * 1600 byte M2U copy pool in 480 KiB main SRAM */
        __shared_pool_end = .;
    } > NPU_MAIN_SRAM

    .npu_sram_work (NOLOAD) : ALIGN(64) {
        __sram_work_start = .;
        *(.npu_sram_work .npu_sram_work.*)
        . = ALIGN(64);
        __sram_work_end = .;
    } > NPU_MAIN_SRAM

    /DISCARD/ : { *(.comment) *(.note.*) }
}

ASSERT(__stacks_top <= 0x84000000 + 384K, "NPU code overflow")
ASSERT(__shared_dsram_end <= 0x3e900000 + 0x4000,
       "initialized shared table exceeds documented 16 KiB region")
ASSERT(__sram_work_end <= 0x3e800000 + 384K, "NPU main SRAM overflow (384K AN7552 minimum)")
