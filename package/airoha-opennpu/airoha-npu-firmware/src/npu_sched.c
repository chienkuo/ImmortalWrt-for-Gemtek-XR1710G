/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * OpenNPU v2 cooperative multi-role scheduler and lock-free SPSC work-stealing
 * pool.
 *
 * Host unit tests compile this file with -DNPU_SCHED_HOST_TEST to verify
 * worker selection, hot-hart avoidance, round-robin fairness, and multi-role
 * masks without RV32 hardware dependencies.
 */
#include "npu_sched.h"

/* -------------------------------------------------------------------------
 * Pure, host-testable least-loaded worker selection algorithm
 * ------------------------------------------------------------------------- */
uint32_t npu_sched_select_worker(const struct npu_sched_select_in *in,
                                 uint32_t *next_rr)
{
    uint32_t active;
    uint32_t best_hart = 0u;
    uint32_t best_score = 0xFFFFFFFFu;
    uint32_t start;
    uint32_t step;

    if (!in || !in->busy_pct_x10 || in->active_harts == 0u)
        return 0u;

    active = in->active_harts;
    if (active > AIROHA_NPU_MAX_HARTS)
        active = AIROHA_NPU_MAX_HARTS;

    if (in->mode == AIROHA_NPU_SCHED_MODE_PINNED || active <= 1u)
        return 0u;

    start = in->rr_cursor % active;

    /* Pass 1: prefer online non-0 slave workers strictly below hot_thresh_x10. */
    for (step = 0u; step < active; step++) {
        uint32_t h = (start + step) % active;
        uint32_t bit = 1u << h;
        uint32_t busy;

        if (h == 0u || h == in->exclude_hart)
            continue;
        if ((in->worker_mask & bit) == 0u || (in->online_mask & bit) == 0u)
            continue;
        busy = in->busy_pct_x10[h];
        if (busy >= in->hot_thresh_x10)
            continue;
        /* Group near-idle harts (< 5%) in the same load bucket for smooth RR. */
        {
            uint32_t bucket = busy / 50u;
            uint32_t score = (bucket << 16) | step;

            if (score < best_score) {
                best_score = score;
                best_hart = h;
            }
        }
    }

    if (best_score != 0xFFFFFFFFu) {
        if (next_rr)
            *next_rr = (best_hart + 1u) % active;
        return best_hart;
    }

    /* Pass 2: if all cool slaves were excluded/busy, allow Hart 0 if eligible and cool. */
    if ((in->worker_mask & 1u) != 0u && in->exclude_hart != 0u &&
        in->busy_pct_x10[0] < in->hot_thresh_x10)
        return 0u;

    /* Pass 3: all workers are hot; pick least-loaded online eligible worker. */
    for (step = 0u; step < active; step++) {
        uint32_t h = (start + step) % active;
        uint32_t bit = 1u << h;
        uint32_t busy;

        if (h == in->exclude_hart)
            continue;
        if ((in->worker_mask & bit) == 0u || (in->online_mask & bit) == 0u)
            continue;
        busy = in->busy_pct_x10[h];
        if (busy < best_score) {
            best_score = busy;
            best_hart = h;
        }
    }

    if (best_score != 0xFFFFFFFFu) {
        if (next_rr)
            *next_rr = (best_hart + 1u) % active;
        return best_hart;
    }

    return 0u;
}

#ifndef NPU_SCHED_HOST_TEST

#include "npu_internal.h"

struct npu_sched_state {
    volatile uint32_t initialized;
    volatile uint32_t mode;
    volatile uint32_t active_harts;
    volatile uint32_t worker_mask;
    volatile uint32_t bg_budget_us;
    volatile uint32_t hot_thresh_x10;
    volatile uint32_t rr_cursor;
    volatile uint32_t job_seq;

    volatile uint32_t jobs_enqueued;
    volatile uint32_t jobs_completed;
    volatile uint32_t jobs_stolen;
    volatile uint32_t rt_jobs;
    volatile uint32_t bg_slices;
    volatile uint32_t last_worker_hart;

    volatile uint32_t hart_online[AIROHA_NPU_MAX_HARTS];
    volatile uint32_t role_mask[AIROHA_NPU_MAX_HARTS];
    volatile uint32_t hart_jobs[AIROHA_NPU_MAX_HARTS];
    volatile uint32_t hart_bg_slices[AIROHA_NPU_MAX_HARTS];

    volatile npu_sched_job_fn handlers[NPU_SCHED_JOB_MAX];

    struct npu_sched_spsc_q rt_q[AIROHA_NPU_MAX_HARTS];
    struct npu_sched_spsc_q bg_q[AIROHA_NPU_MAX_HARTS];
    struct npu_sched_bg_spill bg_spill[AIROHA_NPU_MAX_HARTS];
} __attribute__((aligned(64)));

static struct npu_sched_state g_sched
    __attribute__((section(".npu_sram_work"), aligned(64)));

static int sched_job_ping(uint32_t hart_id, uint32_t *arg0_io,
                          uint32_t arg1, uint32_t budget_us)
{
    (void)hart_id;
    (void)arg0_io;
    (void)budget_us;
    /* BG jobs return 0 when finished (>0 requests another time-slice). */
    return (arg1 == AIROHA_NPU_SCHED_PRIO_BG) ? 0 : NPU_RPC_OK;
}

static int sched_job_rebind_mask(uint32_t hart_id, uint32_t *arg0_io,
                                 uint32_t arg1, uint32_t budget_us)
{
    (void)arg1;
    (void)budget_us;
    if (!arg0_io)
        return NPU_RPC_EINVAL;
    npu_rebind_hart_role_mask(hart_id, *arg0_io);
    return NPU_RPC_OK;
}

void npu_sched_init(uint32_t active_harts)
{
    uint32_t mask;

    if (active_harts > AIROHA_NPU_MAX_HARTS)
        active_harts = AIROHA_NPU_MAX_HARTS;
    mask = (active_harts >= 32u) ? 0xFFFFFFFFu : ((1u << active_harts) - 1u);

    g_sched.active_harts = active_harts;
    g_sched.mode = AIROHA_NPU_SCHED_MODE_AUTO;
    g_sched.worker_mask = mask;
    g_sched.bg_budget_us = NPU_SCHED_DEFAULT_BG_US;
    g_sched.hot_thresh_x10 = NPU_SCHED_DEFAULT_HOT_X10;
    g_sched.rr_cursor = (active_harts > 1u) ? 1u : 0u;
    g_sched.hart_online[0] = 1u;
    g_sched.handlers[NPU_SCHED_JOB_PING] = sched_job_ping;
    g_sched.handlers[NPU_SCHED_JOB_REBIND_MASK] = sched_job_rebind_mask;
    npu_fence_rw_w();
    g_sched.initialized = 1u;
    npu_fence_rw_rw();
}

void npu_sched_register_handler(uint32_t job_type, npu_sched_job_fn fn)
{
    if (job_type >= NPU_SCHED_JOB_MAX)
        return;
    g_sched.handlers[job_type] = fn;
    npu_fence_rw_w();
}

void npu_sched_note_role_mask(uint32_t hart, uint32_t role_mask)
{
    if (hart >= AIROHA_NPU_MAX_HARTS)
        return;
    g_sched.role_mask[hart] = role_mask;
    npu_fence_rw_w();
}

uint32_t npu_sched_get_role_mask(uint32_t hart)
{
    uint32_t m;

    if (hart >= AIROHA_NPU_MAX_HARTS)
        return 0u;
    m = g_sched.role_mask[hart];
    if (m == 0u && npu_sh.role_id[hart] != NPU_ROLE_IDLE &&
        npu_sh.role_id[hart] <= NPU_ROLE_MAX)
        m = 1u << npu_sh.role_id[hart];
    return m;
}

int npu_sched_hart_has_role(uint32_t hart, uint32_t role)
{
    if (hart >= AIROHA_NPU_MAX_HARTS || role == NPU_ROLE_IDLE ||
        role > NPU_ROLE_MAX)
        return 0;
    return (npu_sched_get_role_mask(hart) & (1u << role)) != 0u;
}

static uint32_t sched_online_mask(void)
{
    uint32_t mask = 1u; /* Hart 0 is executing this */
    uint32_t h;

    for (h = 1u; h < g_sched.active_harts; h++) {
        if (g_sched.hart_online[h] && npu_sh.hart_heartbeat[h] != 0u)
            mask |= (1u << h);
    }
    return mask;
}

static uint32_t sched_pick_target(uint32_t exclude_hart)
{
    uint32_t busy[AIROHA_NPU_MAX_HARTS];
    struct npu_sched_select_in sel;
    uint32_t next_rr = g_sched.rr_cursor;
    uint32_t h;
    uint32_t chosen;

    for (h = 0u; h < AIROHA_NPU_MAX_HARTS; h++)
        busy[h] = npu_sh.busy_pct_x10[h];

    sel.mode = g_sched.mode;
    sel.active_harts = g_sched.active_harts;
    sel.worker_mask = g_sched.worker_mask;
    sel.online_mask = sched_online_mask();
    sel.hot_thresh_x10 = g_sched.hot_thresh_x10;
    sel.rr_cursor = g_sched.rr_cursor;
    sel.exclude_hart = exclude_hart;
    sel.busy_pct_x10 = busy;

    chosen = npu_sched_select_worker(&sel, &next_rr);
    g_sched.rr_cursor = next_rr;
    return chosen;
}

static int sched_exec_inline(uint32_t hart, uint32_t job_type, uint32_t arg0,
                             uint32_t arg1, uint32_t *out_elapsed_us)
{
    npu_sched_job_fn fn;
    uint32_t t0, elapsed;
    uint32_t a0 = arg0;
    int rc;

    if (job_type >= NPU_SCHED_JOB_MAX)
        return NPU_RPC_ENOTSUP;
    fn = g_sched.handlers[job_type];
    if (!fn)
        return NPU_RPC_ENOTSUP;

    t0 = npu_now_us();
    rc = fn(hart, &a0, arg1, g_sched.bg_budget_us);
    elapsed = npu_now_us() - t0;

    g_sched.hart_jobs[hart]++;
    g_sched.jobs_completed++;
    g_sched.last_worker_hart = hart;
    if (out_elapsed_us)
        *out_elapsed_us = elapsed;
    return rc;
}

int npu_sched_submit_rt(uint32_t job_type, uint32_t arg0, uint32_t arg1,
                        uint32_t forced_hart, uint32_t *out_exec_hart,
                        uint32_t *out_elapsed_us)
{
    uint32_t target;
    struct npu_sched_spsc_q *q;
    uint32_t tail, head, idx, seq, t_start;
    struct npu_sched_job *slot;

    if (!g_sched.initialized || job_type >= NPU_SCHED_JOB_MAX ||
        !g_sched.handlers[job_type])
        return NPU_RPC_ENOTSUP;

    g_sched.jobs_enqueued++;
    g_sched.rt_jobs++;

    if (forced_hart < g_sched.active_harts) {
        target = forced_hart;
    } else {
        target = sched_pick_target(AIROHA_NPU_MAX_HARTS);
    }

    if (target == 0u || !g_sched.hart_online[target]) {
        if (out_exec_hart)
            *out_exec_hart = 0u;
        return sched_exec_inline(0u, job_type, arg0, arg1, out_elapsed_us);
    }

    q = &g_sched.rt_q[target];
    tail = q->tail;
    head = q->head;
    npu_fence_r_rw();
    if ((tail - head) >= NPU_SCHED_Q_DEPTH) {
        if (out_exec_hart)
            *out_exec_hart = 0u;
        return sched_exec_inline(0u, job_type, arg0, arg1, out_elapsed_us);
    }

    idx = tail & NPU_SCHED_Q_MASK;
    slot = &q->slots[idx];
    seq = ++g_sched.job_seq;
    slot->type = job_type;
    slot->seq = seq;
    slot->arg0 = arg0;
    slot->arg1 = arg1;
    slot->done = 0u;
    slot->exec_hart = target;
    slot->elapsed_us = 0u;
    slot->status = NPU_RPC_FAIL;
    npu_fence_rw_w();
    q->tail = tail + 1u;
    npu_fence_rw_rw();

    t_start = npu_now_us();
    while (slot->done == 0u) {
        npu_fence_r_rw();
        if ((npu_now_us() - t_start) >= NPU_SCHED_RT_TIMEOUT_US) {
            /* Target hart stalled or was clock-gated: cancel & run inline on Hart 0. */
            slot->done = 2u;
            g_sched.hart_online[target] = 0u;
            npu_fence_rw_rw();
            if (out_exec_hart)
                *out_exec_hart = 0u;
            return sched_exec_inline(0u, job_type, arg0, arg1, out_elapsed_us);
        }
    }

    npu_fence_r_rw();
    if (forced_hart >= g_sched.active_harts && target != 0u)
        g_sched.jobs_stolen++;
    g_sched.jobs_completed++;
    g_sched.last_worker_hart = slot->exec_hart;
    if (out_exec_hart)
        *out_exec_hart = slot->exec_hart;
    if (out_elapsed_us)
        *out_elapsed_us = slot->elapsed_us;
    return (int)slot->status;
}

static int sched_enqueue_bg_on(uint32_t target, uint32_t job_type,
                               uint32_t arg0, uint32_t arg1)
{
    struct npu_sched_spsc_q *q = &g_sched.bg_q[target];
    uint32_t tail = q->tail;
    uint32_t head = q->head;
    uint32_t idx;
    struct npu_sched_job *slot;

    npu_fence_r_rw();
    if ((tail - head) >= NPU_SCHED_Q_DEPTH)
        return NPU_RPC_EBUSY;

    idx = tail & NPU_SCHED_Q_MASK;
    slot = &q->slots[idx];
    slot->type = job_type;
    slot->seq = ++g_sched.job_seq;
    slot->arg0 = arg0;
    slot->arg1 = arg1;
    slot->done = 0u;
    slot->exec_hart = target;
    slot->elapsed_us = 0u;
    slot->status = NPU_RPC_OK;
    npu_fence_rw_w();
    q->tail = tail + 1u;
    npu_fence_rw_rw();
    return NPU_RPC_OK;
}

int npu_sched_submit_bg(uint32_t job_type, uint32_t arg0, uint32_t arg1,
                        uint32_t *out_target_hart)
{
    uint32_t target;
    int rc;

    if (!g_sched.initialized || job_type >= NPU_SCHED_JOB_MAX ||
        !g_sched.handlers[job_type])
        return NPU_RPC_ENOTSUP;

    target = sched_pick_target(AIROHA_NPU_MAX_HARTS);
    rc = sched_enqueue_bg_on(target, job_type, arg0, arg1);
    if (rc != NPU_RPC_OK && target != 0u) {
        target = 0u;
        rc = sched_enqueue_bg_on(0u, job_type, arg0, arg1);
    }
    if (rc != NPU_RPC_OK)
        return rc;

    g_sched.jobs_enqueued++;
    if (target != 0u)
        g_sched.jobs_stolen++;
    g_sched.last_worker_hart = target;
    if (out_target_hart)
        *out_target_hart = target;
    return NPU_RPC_OK;
}

void npu_sched_pump_spill(void)
{
    uint32_t h;

    if (!g_sched.initialized)
        return;

    for (h = 0u; h < g_sched.active_harts; h++) {
        struct npu_sched_bg_spill *sp = &g_sched.bg_spill[h];

        if (sp->valid == 0u)
            continue;
        npu_fence_r_rw();
        {
            uint32_t type = sp->type;
            uint32_t a0 = sp->arg0;
            uint32_t a1 = sp->arg1;
            uint32_t dst = sched_pick_target(h);

            if (sched_enqueue_bg_on(dst, type, a0, a1) == NPU_RPC_OK) {
                sp->valid = 0u;
                g_sched.jobs_stolen++;
                g_sched.last_worker_hart = dst;
                npu_fence_rw_rw();
            }
        }
    }
}

int npu_sched_poll_hart(uint32_t hart_id)
{
    struct npu_sched_spsc_q *rq;
    struct npu_sched_spsc_q *bq;
    int did_work = 0;

    if (hart_id >= AIROHA_NPU_MAX_HARTS || !g_sched.initialized)
        return 0;

    g_sched.hart_online[hart_id] = 1u;

    /* 1. Always drain RT jobs first (lowest latency). */
    rq = &g_sched.rt_q[hart_id];
    while (rq->head != rq->tail) {
        uint32_t head = rq->head;
        uint32_t idx = head & NPU_SCHED_Q_MASK;
        struct npu_sched_job *slot = &rq->slots[idx];

        npu_fence_r_rw();
        if (slot->done == 0u) {
            uint32_t type = slot->type;
            uint32_t a0 = slot->arg0;
            uint32_t a1 = slot->arg1;
            npu_sched_job_fn fn = (type < NPU_SCHED_JOB_MAX) ?
                                  g_sched.handlers[type] : (npu_sched_job_fn)0;
            uint32_t t0 = npu_now_us();
            int rc = fn ? fn(hart_id, &a0, a1, g_sched.bg_budget_us) : NPU_RPC_ENOTSUP;
            uint32_t elapsed = npu_now_us() - t0;

            slot->arg0 = a0;
            slot->exec_hart = hart_id;
            slot->elapsed_us = elapsed;
            slot->status = rc;
            g_sched.hart_jobs[hart_id]++;
            npu_fence_rw_w();
            if (slot->done == 0u)
                slot->done = 1u;
            did_work = 1;
        }
        rq->head = head + 1u;
        npu_fence_rw_rw();
    }

    /* 2. Run at most ONE BG time-slice per tick so packet/mbox latency stays bounded. */
    bq = &g_sched.bg_q[hart_id];
    if (bq->head != bq->tail) {
        uint32_t head = bq->head;
        uint32_t idx = head & NPU_SCHED_Q_MASK;
        struct npu_sched_job *slot = &bq->slots[idx];

        npu_fence_r_rw();
        {
            uint32_t type = slot->type;
            uint32_t a0 = slot->arg0;
            uint32_t a1 = slot->arg1;
            npu_sched_job_fn fn = (type < NPU_SCHED_JOB_MAX) ?
                                  g_sched.handlers[type] : (npu_sched_job_fn)0;
            uint32_t budget = g_sched.bg_budget_us;
            int more = 0;

            if (fn) {
                more = fn(hart_id, &a0, a1, budget);
                g_sched.hart_bg_slices[hart_id]++;
                did_work = 1;
            }
            if (more > 0) {
                /*
                 * Cooperative yield: if this hart became hot and AUTO mode is
                 * active, spill remaining slices to Hart 0 for work-stealing
                 * migration onto a cooler idle hart.
                 */
                if (g_sched.mode == AIROHA_NPU_SCHED_MODE_AUTO &&
                    g_sched.active_harts > 1u &&
                    npu_sh.busy_pct_x10[hart_id] >= g_sched.hot_thresh_x10 &&
                    g_sched.bg_spill[hart_id].valid == 0u) {
                    struct npu_sched_bg_spill *sp = &g_sched.bg_spill[hart_id];

                    sp->type = type;
                    sp->arg0 = a0;
                    sp->arg1 = a1;
                    sp->from_hart = hart_id;
                    npu_fence_rw_w();
                    sp->valid = 1u;
                    bq->head = head + 1u;
                    npu_fence_rw_rw();
                } else {
                    slot->arg0 = a0;
                    npu_fence_rw_w();
                }
            } else {
                slot->done = 1u;
                g_sched.hart_jobs[hart_id]++;
                bq->head = head + 1u;
                npu_fence_rw_rw();
            }
        }
    }

    if (did_work)
        npu_hart_mark_busy(hart_id);
    return did_work;
}

void npu_sched_get_stats(struct airoha_npu_sched_stats *out)
{
    uint32_t h;
    uint32_t total_jobs = 0u;
    uint32_t total_slices = 0u;
    uint32_t pending = 0u;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->mode = g_sched.mode;
    out->worker_mask = g_sched.worker_mask;
    out->active_workers = sched_online_mask();
    out->bg_budget_us = g_sched.bg_budget_us;
    out->hot_thresh_x10 = g_sched.hot_thresh_x10;
    out->jobs_enqueued = g_sched.jobs_enqueued;
    out->jobs_stolen = g_sched.jobs_stolen;
    out->rt_jobs = g_sched.rt_jobs;
    out->last_worker_hart = g_sched.last_worker_hart;

    for (h = 0u; h < AIROHA_NPU_MAX_HARTS; h++) {
        uint32_t hj = g_sched.hart_jobs[h];
        uint32_t hs = g_sched.hart_bg_slices[h];
        uint32_t qpend = g_sched.bg_q[h].tail - g_sched.bg_q[h].head;

        out->role_mask[h] = npu_sched_get_role_mask(h);
        out->hart_jobs[h] = hj;
        out->hart_bg_slices[h] = hs;
        out->busy_pct_x10[h] = npu_sh.busy_pct_x10[h];
        total_jobs += hj;
        total_slices += hs;
        pending += qpend + (g_sched.bg_spill[h].valid ? 1u : 0u);
    }
    out->jobs_completed = total_jobs;
    out->bg_slices = total_slices;
    out->bg_pending = pending;
}

int npu_sched_handle_mbox(uint32_t hart_id, void *payload, uint16_t len)
{
    struct airoha_npu_mbox_slot *slot = (struct airoha_npu_mbox_slot *)payload;
    uint32_t h;

    (void)hart_id;
    if (!slot || len > sizeof(slot->payload))
        return NPU_RPC_EINVAL;

    switch (slot->cmd_opcode) {
    case AIROHA_NPU_SCHED_CMD_GET_STATS: {
        struct airoha_npu_sched_stats st;

        npu_sched_get_stats(&st);
        memcpy(slot->payload, &st, sizeof(st));
        slot->payload_bytes = sizeof(st);
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_SCHED_CMD_SET_CONFIG: {
        struct airoha_npu_sched_cfg cfg;
        uint32_t max_mask = (g_sched.active_harts >= 32u) ?
                            0xFFFFFFFFu : ((1u << g_sched.active_harts) - 1u);

        if (len < sizeof(cfg))
            return NPU_RPC_EINVAL;
        memcpy(&cfg, slot->payload, sizeof(cfg));
        if (cfg.mode > AIROHA_NPU_SCHED_MODE_AUTO)
            return NPU_RPC_EINVAL;
        g_sched.mode = cfg.mode;
        if (cfg.worker_mask != 0u)
            g_sched.worker_mask = cfg.worker_mask & max_mask;
        if (g_sched.worker_mask == 0u)
            g_sched.worker_mask = 1u;
        if (cfg.bg_budget_us >= NPU_SCHED_MIN_BG_US &&
            cfg.bg_budget_us <= NPU_SCHED_MAX_BG_US)
            g_sched.bg_budget_us = cfg.bg_budget_us;
        if (cfg.hot_thresh_x10 >= 100u && cfg.hot_thresh_x10 <= 1000u)
            g_sched.hot_thresh_x10 = cfg.hot_thresh_x10;
        npu_fence_rw_rw();
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    }
    case AIROHA_NPU_SCHED_CMD_SET_ROLE_MASK: {
        struct airoha_npu_sched_role_mask_req req;
        uint32_t valid_bits = ((1u << (NPU_ROLE_MAX + 1u)) - 1u) & ~1u;
        uint32_t exec_h = 0u;
        int rc;

        if (len < sizeof(req))
            return NPU_RPC_EINVAL;
        memcpy(&req, slot->payload, sizeof(req));
        if (req.hart >= g_sched.active_harts)
            return NPU_RPC_EINVAL;
        req.role_mask &= valid_bits;
        /* Hart 0 must always retain supervisor capability. */
        if (req.hart == 0u)
            req.role_mask |= (1u << NPU_ROLE_SUPERVISOR);
        rc = npu_sched_submit_rt(NPU_SCHED_JOB_REBIND_MASK, req.role_mask, 0u,
                                 req.hart, &exec_h, (uint32_t *)0);
        slot->payload_bytes = 0u;
        return rc;
    }
    case AIROHA_NPU_SCHED_CMD_RESET_STATS:
        g_sched.jobs_enqueued = 0u;
        g_sched.jobs_completed = 0u;
        g_sched.jobs_stolen = 0u;
        g_sched.rt_jobs = 0u;
        g_sched.bg_slices = 0u;
        for (h = 0u; h < AIROHA_NPU_MAX_HARTS; h++) {
            g_sched.hart_jobs[h] = 0u;
            g_sched.hart_bg_slices[h] = 0u;
        }
        npu_fence_rw_rw();
        slot->payload_bytes = 0u;
        return NPU_RPC_OK;
    case AIROHA_NPU_SCHED_CMD_PING_JOB: {
        struct airoha_npu_sched_ping_req req;
        struct airoha_npu_sched_ping_rsp rsp;
        uint32_t exec_h = 0u;
        uint32_t lat_us = 0u;
        int rc;

        memset(&req, 0, sizeof(req));
        if (len >= sizeof(req))
            memcpy(&req, slot->payload, sizeof(req));
        if (req.prio == AIROHA_NPU_SCHED_PRIO_BG) {
            rc = npu_sched_submit_bg(NPU_SCHED_JOB_PING, req.seq,
                                     AIROHA_NPU_SCHED_PRIO_BG, &exec_h);
        } else {
            rc = npu_sched_submit_rt(NPU_SCHED_JOB_PING, req.seq,
                                     AIROHA_NPU_SCHED_PRIO_RT,
                                     AIROHA_NPU_MAX_HARTS, &exec_h, &lat_us);
        }
        if (rc != NPU_RPC_OK)
            return rc;
        rsp.exec_hart = exec_h;
        rsp.prio = req.prio;
        rsp.latency_us = lat_us;
        rsp.seq = req.seq;
        memcpy(slot->payload, &rsp, sizeof(rsp));
        slot->payload_bytes = sizeof(rsp);
        return NPU_RPC_OK;
    }
    default:
        return NPU_RPC_ENOTSUP;
    }
}

#endif /* NPU_SCHED_HOST_TEST */
