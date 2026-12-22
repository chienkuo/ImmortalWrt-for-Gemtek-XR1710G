/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU RV32IMAC multi-hart boot vector.
 *
 * Hart 0 clears .bss and then publishes NPU_BOOT_SYNC_MAGIC at
 * NPU_SHMEM_BASE + 0x6c (the boot_sync word in npu_shared.h).  Other harts
 * spin on that word before touching .bss/.data, so they never observe a
 * partially zeroed database.  The host loads npu_data.bin (boot_sync = 0)
 * before starting any hart and releases the secondary harts after hart 0
 * reports MIB13 ready; single-hart warm reboots also pass the barrier.
 */
    .section .text.boot, "ax", @progbits
    .global _npu_boot_entry
    .type   _npu_boot_entry, @function

    .equ    NPU_SHMEM_BOOT_SYNC, 0x3e90006c
    .equ    NPU_BOOT_MAGIC,      0x424f4f54

_npu_boot_entry:
    csrci   mstatus, 8                  /* disable M-mode interrupts */

    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop

    la      t0, npu_trap_entry
    csrw    mtvec, t0

    csrr    a0, mhartid
    andi    a0, a0, 7
    la      t0, __stacks_top
    slli    t1, a0, 12                  /* 4 KiB per hart */
    sub     sp, t0, t1

    bnez    a0, .Lwait_bss
    /* Hart 0: invalidate the barrier, clear BSS, publish the barrier. */
    li      t0, NPU_SHMEM_BOOT_SYNC
    sw      zero, 0(t0)
    fence   rw, rw

    la      t1, __bss_start
    la      t2, __bss_end
.Lbss_loop:
    bgeu    t1, t2, .Lbss_done
    sw      zero, 0(t1)
    addi    t1, t1, 4
    j       .Lbss_loop
.Lbss_done:
    fence   rw, rw
    la      t0, __bss_start
    andi    t0, t0, -64
    la      t2, __bss_end
.Lbss_flush_loop:
    bgeu    t0, t2, .Lbss_flush_done
    .word   0xFC028073                  /* dcache clean+inv line (64B stride, rs1 = t0) */
    addi    t0, t0, 64
    j       .Lbss_flush_loop
.Lbss_flush_done:
    /* Clear uncached on-chip Main SRAM work pool (.npu_sram_work) before waking slaves. */
    la      t1, __sram_work_start
    la      t2, __sram_work_end
.Lsram_work_loop:
    bgeu    t1, t2, .Lsram_work_done
    sw      zero, 0(t1)
    addi    t1, t1, 4
    j       .Lsram_work_loop
.Lsram_work_done:
    fence   rw, rw
    li      t3, NPU_BOOT_MAGIC
    li      t0, NPU_SHMEM_BOOT_SYNC
    sw      t3, 0(t0)
    fence   rw, rw
    j       .Lgo

.Lwait_bss:
    li      t0, NPU_SHMEM_BOOT_SYNC
    li      t3, NPU_BOOT_MAGIC
.Lwait_loop:
    lw      t1, 0(t0)
    fence   r, rw                       /* acquire */
    bne     t1, t3, .Lwait_loop

.Lgo:
    fence   rw, rw
    fence.i
    call    npu_hart_main
.Lhalt:
    wfi
    j       .Lhalt
    .size   _npu_boot_entry, . - _npu_boot_entry

    .section .text, "ax", @progbits
    .global npu_trap_entry
    .type   npu_trap_entry, @function
npu_trap_entry:
    csrr    a0, mcause
    csrr    a1, mepc
    csrr    a2, mtval
    call    npu_trap_handler
.Ltrap_halt:
    wfi
    j       .Ltrap_halt
    .size   npu_trap_entry, . - npu_trap_entry
