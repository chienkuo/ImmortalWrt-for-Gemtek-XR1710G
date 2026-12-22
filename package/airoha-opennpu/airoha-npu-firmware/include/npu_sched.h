/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU v2 cooperative multi-role scheduler and lock-free SPSC work-stealing
 * pool placed in uncached on-chip Main SRAM (.npu_sram_work).
 *
 * Design invariants:
 *  - Zero RV32A AMO instructions on uncached SRAM (avoids bus-bridge mcause=7).
 *  - Hart 0 (Supervisor, serialized by host mbox_lock[0]) is the sole producer
 *    for every per-hart SPSC RT and BG queue; each worker hart h is the sole
 *    consumer of its own rings, synchronized via RISC-V fence rw,w / r,rw.
 *  - Real-time packet/mailbox paths are never starved: each poll tick drains
 *    RT jobs first and executes at most one BG slice bounded by bg_budget_us.
 *  - If a BG worker becomes hot (busy_pct_x10 >= hot_thresh_x10), remaining
 *    slices yield into a spill slot and are migrated by Hart 0 to an idle hart.
 */
#ifndef NPU_SCHED_H
#define NPU_SCHED_H

#include <stdint.h>
#include "airoha_npu_mbox.h"

#define NPU_SCHED_Q_DEPTH           4u
#define NPU_SCHED_Q_MASK            (NPU_SCHED_Q_DEPTH - 1u)
#define NPU_SCHED_DEFAULT_BG_US     500u
#define NPU_SCHED_DEFAULT_HOT_X10   650u  /* 65.0% busy threshold */
#define NPU_SCHED_MIN_BG_US         50u
#define NPU_SCHED_MAX_BG_US         5000u
#define NPU_SCHED_RT_TIMEOUT_US     15000u

enum npu_sched_job_type {
    NPU_SCHED_JOB_NONE        = 0,
    NPU_SCHED_JOB_PING        = 1,
    NPU_SCHED_JOB_REBIND_MASK = 2,
    NPU_SCHED_JOB_TCN_INFER   = 3,
    NPU_SCHED_JOB_TCN_TRAIN   = 4,
    NPU_SCHED_JOB_MAX         = 5,
};

struct npu_sched_job {
    volatile uint32_t type;
    volatile uint32_t seq;
    volatile uint32_t arg0;
    volatile uint32_t arg1;
    volatile uint32_t done;         /* 0=pending, 1=done, 2=cancelled */
    volatile uint32_t exec_hart;
    volatile uint32_t elapsed_us;
    volatile int32_t  status;
};

struct npu_sched_spsc_q {
    volatile uint32_t head;         /* consumer-owned */
    volatile uint32_t tail;         /* producer-owned */
    struct npu_sched_job slots[NPU_SCHED_Q_DEPTH];
};

struct npu_sched_bg_spill {
    volatile uint32_t valid;        /* 1 = awaiting Hart 0 re-dispatch */
    volatile uint32_t type;
    volatile uint32_t arg0;
    volatile uint32_t arg1;
    volatile uint32_t from_hart;
};

/*
 * Pure worker selection input/output — shared by firmware and host unit tests.
 */
struct npu_sched_select_in {
    uint32_t mode;
    uint32_t active_harts;
    uint32_t worker_mask;
    uint32_t online_mask;
    uint32_t hot_thresh_x10;
    uint32_t rr_cursor;
    uint32_t exclude_hart;          /* NPU_HARTS_MAX = none */
    const uint32_t *busy_pct_x10;
};

uint32_t npu_sched_select_worker(const struct npu_sched_select_in *in,
                                 uint32_t *next_rr);

/*
 * Job execution callback:
 *   - For RT jobs: returns NPU_RPC_OK (or error) in a single invocation.
 *   - For BG jobs: executes up to budget_us of work; returns >0 if more slices
 *     remain (remaining work count written back to *arg0_io), 0 when finished.
 */
typedef int (*npu_sched_job_fn)(uint32_t hart_id, uint32_t *arg0_io,
                                uint32_t arg1, uint32_t budget_us);

/* Firmware runtime API (compiled into RV32 firmware). */
void npu_sched_init(uint32_t active_harts);
void npu_sched_register_handler(uint32_t job_type, npu_sched_job_fn fn);
void npu_sched_note_role_mask(uint32_t hart, uint32_t role_mask);
uint32_t npu_sched_get_role_mask(uint32_t hart);
int  npu_sched_hart_has_role(uint32_t hart, uint32_t role);

int  npu_sched_submit_rt(uint32_t job_type, uint32_t arg0, uint32_t arg1,
                         uint32_t forced_hart, uint32_t *out_exec_hart,
                         uint32_t *out_elapsed_us);
int  npu_sched_submit_bg(uint32_t job_type, uint32_t arg0, uint32_t arg1,
                         uint32_t *out_target_hart);
int  npu_sched_poll_hart(uint32_t hart_id);
void npu_sched_pump_spill(void);
void npu_sched_get_stats(struct airoha_npu_sched_stats *out);
int  npu_sched_handle_mbox(uint32_t hart_id, void *payload, uint16_t len);

#endif /* NPU_SCHED_H */
