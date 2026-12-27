/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MFUNC_TCN: OpenNPU RV32IMAC Q16/Q15 1D-TCN inference & background online
 * SGD micro-engine backed by the cooperative work-stealing scheduler.
 *
 * All cross-hart shared state (weights[2], 512-sample ring, staging buffers,
 * scratchpad) resides in uncached on-chip Main SRAM (.npu_sram_work), keeping
 * per-hart stack usage < 256 bytes and avoiding DDR cache-line aliasing.
 */
#include "npu_internal.h"
#include "npu_sched.h"
#include "algo_tcn.h"

#define NPU_TCN_TRAIN_DRY_RUN   1u

struct npu_tcn_rt_ctx {
    struct npu_tcn_engine eng;

    /* Staging buffer for serialized RT inference job (Hart 0 -> worker -> Hart 0). */
    uint16_t rt_seq[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH];
    uint16_t rt_base_weight;
    uint16_t rt_reserved;
    struct npu_tcn_pred_q16 rt_pred;

    /* Staging buffers for BG online SGD job (double-buffered, single active batch). */
    volatile uint32_t bg_busy;
    volatile uint32_t pending_train_steps;
    volatile uint32_t train_bank;
    volatile uint32_t train_ring_snap;
    volatile uint32_t train_skip_idx;
    volatile uint32_t selftest_train_done;
    volatile uint32_t last_exec_hart;
    volatile uint32_t last_train_hart;
    volatile uint32_t last_infer_us;
    volatile uint32_t last_train_slice_us;

    struct npu_tcn_sample_q15 dry_samples[2];
} __attribute__((aligned(64)));

/* Kept in regular .bss (cached DRAM), NOT .npu_sram_work: main SRAM is the
 * scarce resource for the WFDMA/WFO ring layout (WFO_MAIN_TOTAL_BYTES must
 * fit above the static work end).  g_tcn is pure-software Q16 state with no
 * DMA visibility requirement; DRAM access is proven (all .bss lives there).
 * Placing it in SRAM pushed __sram_work_end to the point where
 * mt7996_wfo_boot_init() refused pool init (silicon-verified: telemetry
 * flags stayed 0, RX pool empty, host probe aborted). */
static struct npu_tcn_rt_ctx g_tcn __attribute__((aligned(64)));

static int tcn_job_infer(uint32_t hart_id, uint32_t *arg0_io,
                         uint32_t arg1, uint32_t budget_us)
{
    uint32_t bank;
    struct npu_tcn_pred_q16 pred;

    (void)arg0_io;
    (void)arg1;
    (void)budget_us;

    npu_fence_r_rw();
    bank = g_tcn.eng.active_bank & 1u;
    npu_tcn_predict_cbf(&g_tcn.eng.w[bank], g_tcn.eng.breaker_tripped,
                        g_tcn.rt_seq, g_tcn.rt_base_weight,
                        &g_tcn.eng.infer_cache, &pred);
    g_tcn.rt_pred = pred;
    g_tcn.last_exec_hart = hart_id;
    npu_fence_rw_w();
    return NPU_RPC_OK;
}

static int tcn_job_train_slice(uint32_t hart_id, uint32_t *arg0_io,
                               uint32_t arg1, uint32_t budget_us)
{
    uint32_t steps_rem = arg0_io ? *arg0_io : 0u;
    uint32_t dry_run = (arg1 & NPU_TCN_TRAIN_DRY_RUN) != 0u;
    uint32_t bank = g_tcn.train_bank & 1u;
    uint32_t t0 = npu_now_us();
    uint32_t done = 0u;
    uint32_t seed;

    npu_fence_r_rw();
    seed = g_tcn.eng.rng_seed;
    if (seed == 0u)
        seed = 0x9E3779B9u;

    while (steps_rem > 0u && done < NPU_TCN_STEPS_PER_SLICE) {
        const struct npu_tcn_sample_q15 *smp;

        if (dry_run) {
            smp = &g_tcn.dry_samples[done & 1u];
        } else {
            uint32_t snap = g_tcn.train_ring_snap;
            uint32_t idx;

            if (snap == 0u) {
                steps_rem = 0u;
                break;
            }
            seed = seed * 1664525u + 1013904223u;
            idx = seed % snap;
            if (snap > 1u && idx == g_tcn.train_skip_idx)
                idx = (idx + 1u) % snap;
            smp = &g_tcn.eng.ring[idx];
        }

        npu_tcn_sgd_step_q16(&g_tcn.eng.w[bank], smp,
                             NPU_TCN_DEFAULT_LR_Q16,
                             NPU_TCN_DEFAULT_L2_Q16,
                             &g_tcn.eng.train_scratch);
        done++;
        steps_rem--;
        if ((npu_now_us() - t0) >= budget_us)
            break;
    }

    g_tcn.eng.rng_seed = seed;
    g_tcn.last_train_hart = hart_id;
    g_tcn.last_train_slice_us = npu_now_us() - t0;
    g_tcn.pending_train_steps = steps_rem;
    if (dry_run)
        g_tcn.selftest_train_done += done;

    if (steps_rem > 0u) {
        if (arg0_io)
            *arg0_io = steps_rem;
        npu_fence_rw_w();
        return 1; /* Yield back to scheduler for next tick or migration */
    }

    /* Finalize batch: validate weights and atomically flip active_bank. */
    if (!dry_run) {
        if (npu_tcn_weights_valid(&g_tcn.eng.w[bank])) {
            npu_fence_rw_w();
            g_tcn.eng.active_bank = bank;
            g_tcn.eng.train_steps += NPU_TCN_TRAIN_BATCH;
            g_tcn.eng.train_batches++;
        }
    }

    if (arg0_io)
        *arg0_io = 0u;
    npu_fence_rw_w();
    g_tcn.bg_busy = 0u;
    npu_fence_rw_rw();
    return 0; /* Batch completed */
}

static int tcn_launch_bg_train(uint32_t steps, uint32_t flags,
                               uint32_t *out_target_hart)
{
    uint32_t active, inactive;
    int rc;

    if (g_tcn.bg_busy)
        return NPU_RPC_EBUSY;

    active = g_tcn.eng.active_bank & 1u;
    inactive = active ^ 1u;
    memcpy(&g_tcn.eng.w[inactive], &g_tcn.eng.w[active],
           sizeof(g_tcn.eng.w[inactive]));

    g_tcn.train_bank = inactive;
    g_tcn.train_ring_snap = g_tcn.eng.ring_count;
    g_tcn.train_skip_idx = g_tcn.eng.ring_head;
    g_tcn.pending_train_steps = steps;
    g_tcn.selftest_train_done = 0u;
    g_tcn.bg_busy = 1u;
    npu_fence_rw_w();

    rc = npu_sched_submit_bg(NPU_SCHED_JOB_TCN_TRAIN, steps, flags,
                             out_target_hart);
    if (rc != NPU_RPC_OK) {
        g_tcn.pending_train_steps = 0u;
        g_tcn.bg_busy = 0u;
        npu_fence_rw_w();
    }
    return rc;
}

void npu_tcn_app_init(void)
{
    memset(&g_tcn, 0, sizeof(g_tcn));
    npu_tcn_engine_init(&g_tcn.eng);
    npu_sched_register_handler(NPU_SCHED_JOB_TCN_INFER, tcn_job_infer);
    npu_sched_register_handler(NPU_SCHED_JOB_TCN_TRAIN, tcn_job_train_slice);
    npu_fence_rw_rw();
}

int npu_tcn_handle_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;

    switch (slot->cmd_opcode) {
    case AIROHA_NPU_TCN_CMD_GET_STATS: {
        struct airoha_npu_tcn_stats st;

        memset(&st, 0, sizeof(st));
        st.enabled = 1u;
        st.param_count = NPU_TCN_PARAM_COUNT;
        st.inferences = g_tcn.eng.inferences;
        st.train_steps = g_tcn.eng.train_steps;
        st.train_batches = g_tcn.eng.train_batches;
        st.ring_count = g_tcn.eng.ring_count;
        st.ring_cap = NPU_TCN_RING_CAP;
        st.mae_count = g_tcn.eng.mae_count;
        st.rolling_mae_q15 = g_tcn.eng.rolling_mae_q15;
        st.breaker_tripped = g_tcn.eng.breaker_tripped;
        st.last_exec_hart = g_tcn.last_exec_hart;
        st.last_train_hart = g_tcn.last_train_hart;
        st.last_infer_us = g_tcn.last_infer_us;
        st.last_train_slice_us = g_tcn.last_train_slice_us;
        st.pending_train_steps = g_tcn.pending_train_steps;
        st.active_w_bank = g_tcn.eng.active_bank & 1u;
        memcpy(slot->payload, &st, sizeof(st));
        slot->payload_bytes = sizeof(st);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TCN_CMD_RESET: {
        uint32_t t0 = npu_now_us();

        while (g_tcn.bg_busy && (npu_now_us() - t0) < 20000u)
            npu_fence_r_rw();
        npu_tcn_engine_init(&g_tcn.eng);
        g_tcn.pending_train_steps = 0u;
        g_tcn.bg_busy = 0u;
        g_tcn.last_infer_us = 0u;
        g_tcn.last_train_slice_us = 0u;
        npu_fence_rw_rw();
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TCN_CMD_INFER: {
        struct airoha_npu_tcn_infer_req req;
        struct airoha_npu_tcn_infer_rsp rsp;
        uint32_t exec_h = 0u;
        uint32_t infer_us = 0u;
        uint32_t train_target = 0u;
        uint8_t train_queued = 0u;
        int rc;

        if (len < sizeof(req))
            return NPU_RPC_EINVAL;
        memcpy(&req, slot->payload, sizeof(req));
        npu_tcn_pad_sequence(req.x_q15, req.seq_len, g_tcn.rt_seq);
        g_tcn.rt_base_weight = req.base_weight;

        if ((req.flags & AIROHA_NPU_TCN_F_HAS_LABEL) != 0u) {
            npu_tcn_observe_q15(&g_tcn.eng, g_tcn.rt_seq,
                                req.label_risk_q15, req.label_stab_q15,
                                g_tcn.bg_busy == 0u ? 1 : 0);
        }

        npu_fence_rw_w();
        rc = npu_sched_submit_rt(NPU_SCHED_JOB_TCN_INFER, 0u, 0u,
                                 AIROHA_NPU_MAX_HARTS, &exec_h, &infer_us);
        if (rc != NPU_RPC_OK)
            return rc;

        g_tcn.eng.inferences++;
        g_tcn.last_exec_hart = exec_h;
        g_tcn.last_infer_us = infer_us;

        if ((req.flags & AIROHA_NPU_TCN_F_DO_TRAIN) != 0u &&
            g_tcn.eng.ring_count >= NPU_TCN_TRAIN_MIN_RING &&
            g_tcn.bg_busy == 0u) {
            if (tcn_launch_bg_train(NPU_TCN_TRAIN_BATCH, 0u,
                                    &train_target) == NPU_RPC_OK)
                train_queued = 1u;
        }

        memset(&rsp, 0, sizeof(rsp));
        rsp.risk_q15 = g_tcn.rt_pred.risk_q15;
        rsp.stability_q15 = g_tcn.rt_pred.stability_q15;
        rsp.factor_q16 = g_tcn.rt_pred.factor_q16;
        rsp.eff_weight = g_tcn.rt_pred.eff_weight;
        rsp.formula_fallback = g_tcn.rt_pred.formula_fallback;
        rsp.breaker_tripped = g_tcn.rt_pred.breaker_tripped;
        rsp.exec_hart = (uint8_t)exec_h;
        rsp.train_queued = train_queued;
        rsp.infer_us = (uint16_t)(infer_us > 65535u ? 65535u : infer_us);
        rsp.rolling_mae_q15 = g_tcn.eng.rolling_mae_q15;
        rsp.inferences = g_tcn.eng.inferences;
        rsp.train_steps = g_tcn.eng.train_steps;
        rsp.ring_count = g_tcn.eng.ring_count;
        rsp.last_train_hart = g_tcn.last_train_hart;

        memcpy(slot->payload, &rsp, sizeof(rsp));
        slot->payload_bytes = sizeof(rsp);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_TCN_CMD_SELFTEST: {
        struct airoha_npu_tcn_selftest_rsp rsp;
        uint32_t exec_h1 = 0u, exec_h2 = 0u;
        uint32_t us1 = 0u, us2 = 0u;
        uint32_t idle_risk, idle_fac, cong_risk, cong_fac;
        uint32_t train_target = 0u;
        uint32_t t_wait;
        int rc1, rc2;

        npu_tcn_build_selftest_inputs(g_tcn.dry_samples[0].x_q15,
                                      g_tcn.dry_samples[1].x_q15);
        g_tcn.dry_samples[0].y_q15[0] = 3277u;  /* 0.10 risk */
        g_tcn.dry_samples[0].y_q15[1] = 31130u; /* 0.95 stability */
        g_tcn.dry_samples[1].y_q15[0] = 29491u; /* 0.90 risk */
        g_tcn.dry_samples[1].y_q15[1] = 6554u;  /* 0.20 stability */

        /* 1. Idle trajectory RT inference on pooled worker hart */
        memcpy(g_tcn.rt_seq, g_tcn.dry_samples[0].x_q15, sizeof(g_tcn.rt_seq));
        g_tcn.rt_base_weight = 10u;
        npu_fence_rw_w();
        rc1 = npu_sched_submit_rt(NPU_SCHED_JOB_TCN_INFER, 0u, 0u,
                                  AIROHA_NPU_MAX_HARTS, &exec_h1, &us1);
        idle_risk = g_tcn.rt_pred.risk_q15;
        idle_fac = g_tcn.rt_pred.factor_q16;

        /* 2. Congested trajectory RT inference on pooled worker hart */
        memcpy(g_tcn.rt_seq, g_tcn.dry_samples[1].x_q15, sizeof(g_tcn.rt_seq));
        g_tcn.rt_base_weight = 10u;
        npu_fence_rw_w();
        rc2 = npu_sched_submit_rt(NPU_SCHED_JOB_TCN_INFER, 0u, 0u,
                                  AIROHA_NPU_MAX_HARTS, &exec_h2, &us2);
        cong_risk = g_tcn.rt_pred.risk_q15;
        cong_fac = g_tcn.rt_pred.factor_q16;

        /* 3. Exercise 2-step dry-run BG SGD training on a worker hart */
        t_wait = npu_now_us();
        while (g_tcn.bg_busy && (npu_now_us() - t_wait) < 20000u)
            npu_fence_r_rw();
        if (g_tcn.bg_busy == 0u &&
            tcn_launch_bg_train(2u, NPU_TCN_TRAIN_DRY_RUN,
                                &train_target) == NPU_RPC_OK) {
            t_wait = npu_now_us();
            while (g_tcn.bg_busy && (npu_now_us() - t_wait) < 15000u) {
                /* If routed to Hart 0 (pinned/single-hart), pump local BG queue. */
                if (train_target == 0u)
                    npu_sched_poll_hart(0u);
                npu_fence_r_rw();
            }
        }

        memset(&rsp, 0, sizeof(rsp));
        rsp.idle_risk_q15 = idle_risk;
        rsp.cong_risk_q15 = cong_risk;
        rsp.exec_hart = exec_h2;
        rsp.train_hart = g_tcn.last_train_hart;
        rsp.infer_us = us1 + us2;
        rsp.train_steps_delta = g_tcn.selftest_train_done;
        rsp.passed = (rc1 == NPU_RPC_OK && rc2 == NPU_RPC_OK &&
                      idle_risk < 8192u &&   /* < 0.25 */
                      cong_risk > 24576u &&  /* > 0.75 */
                      idle_fac > cong_fac &&
                      rsp.train_steps_delta >= 2u) ? 1u : 0u;

        g_tcn.last_exec_hart = exec_h2;
        g_tcn.last_infer_us = us2;

        memcpy(slot->payload, &rsp, sizeof(rsp));
        slot->payload_bytes = sizeof(rsp);
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}
