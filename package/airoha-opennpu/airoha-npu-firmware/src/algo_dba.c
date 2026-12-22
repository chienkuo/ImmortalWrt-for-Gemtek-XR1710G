/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * DBA assistance report builder.  Inputs are the host-filled per-T-CONT
 * waterline table and the QDMA1 hardware sample (queue-empty bitmaps plus
 * LMGR free counter).  Outputs are the shared helper reports; this is an
 * assistance/telemetry path and does not program the PON MAC.
 */
#include "algo_dba.h"

uint32_t npu_dba_compute(const struct npu_dba_waterline wl[NPU_DBA_TCONTS],
                         const uint32_t hw_empty_words[8], int hw_valid,
                         uint32_t lmg_free, uint32_t budget_bytes, uint32_t seq,
                         struct npu_dba_report rep[NPU_DBA_TCONTS],
                         struct npu_dba_ctrl *ctrl)
{
    uint32_t t;
    uint32_t active = 0;
    uint32_t any_wl = 0;
    uint64_t total_min = 0;
    uint64_t total_extra = 0;
    uint64_t total_demand = 0;
    uint64_t total_grant = 0;
    uint32_t budget = budget_bytes;
    uint64_t scale_extra;

    if (budget > NPU_DBA_BUDGET_MAX)
        budget = NPU_DBA_BUDGET_MAX;

    for (t = 0; t < NPU_DBA_TCONTS; t++) {
        uint32_t nonempty = 0;
        uint32_t wl_ok;
        uint32_t backlog;
        uint32_t min_grant;
        uint32_t demand;
        uint32_t flags = 0;

        if (hw_valid) {
            uint32_t word = hw_empty_words[(t >> 2) & 7u];
            uint32_t byte = (word >> ((t & 3u) * 8u)) & 0xffu;

            nonempty = (~byte) & 0xffu;
            flags |= NPU_DBA_REP_HW_SAMPLE;
        }
        wl_ok = (wl[t].valid == NPU_DBA_WATERLINE_MAGIC);
        any_wl |= wl_ok;
        backlog = wl_ok ? wl[t].backlog_bytes : 0u;
        min_grant = wl_ok ? wl[t].min_grant_bytes : 0u;
        if (wl_ok)
            flags |= NPU_DBA_REP_HOST_WL;
        demand = backlog > min_grant ? backlog : min_grant;
        if (demand == 0u && nonempty != 0u) {
            flags |= NPU_DBA_REP_UNMEASURED;
            demand = 0u;
        }
        rep[t].valid = 0;
        rep[t].tcont = t;
        rep[t].seq = seq;
        rep[t].backlog_bytes = backlog;
        rep[t].demand_bytes = demand;
        rep[t].grant_bytes = 0;
        rep[t].nonempty_mask = nonempty;
        rep[t].flags = flags;
        if (demand == 0u && nonempty == 0u) {
            rep[t].flags = flags | NPU_DBA_REP_IDLE;
            continue;
        }
        active++;
        if (demand == 0u && nonempty != 0u) {
            /* Hardware says active but the host supplied no byte count. */
            continue;
        }
        rep[t].valid = 1;
        total_demand += demand;
        total_min += min_grant;
        total_extra += demand > min_grant ? demand - min_grant : 0u;
    }

    scale_extra = 0;
    if (budget == 0u) {
        for (t = 0; t < NPU_DBA_TCONTS; t++) {
            if (!rep[t].valid)
                continue;
            rep[t].grant_bytes = rep[t].demand_bytes;
            total_grant += rep[t].grant_bytes;
        }
    } else if (total_min >= budget) {
        /* Minimum grants alone exceed the budget: share proportionally. */
        uint32_t scale = budget;
        uint32_t used = 0;

        for (t = 0; t < NPU_DBA_TCONTS; t++) {
            uint32_t min_grant;
            uint32_t grant;

            if (!rep[t].valid)
                continue;
            min_grant = wl[t].valid == NPU_DBA_WATERLINE_MAGIC ?
                        wl[t].min_grant_bytes : 0u;
            grant = (uint32_t)(((uint64_t)scale * min_grant) / total_min);
            if (t + 1u == NPU_DBA_TCONTS)
                grant = budget > used ? budget - used : 0u;
            if (grant > rep[t].demand_bytes)
                grant = rep[t].demand_bytes;
            rep[t].grant_bytes = grant;
            rep[t].flags |= NPU_DBA_REP_BUDGET_CAP;
            used += grant;
            total_grant += grant;
        }
    } else {
        uint32_t remaining = (uint32_t)((uint64_t)budget - total_min);

        for (t = 0; t < NPU_DBA_TCONTS; t++) {
            uint32_t min_grant;
            uint32_t extra;
            uint32_t grant;

            if (!rep[t].valid)
                continue;
            min_grant = wl[t].valid == NPU_DBA_WATERLINE_MAGIC ?
                        wl[t].min_grant_bytes : 0u;
            extra = rep[t].demand_bytes > min_grant ?
                    rep[t].demand_bytes - min_grant : 0u;
            grant = min_grant;
            if (total_extra) {
                uint32_t share = (uint32_t)(((uint64_t)extra * remaining) /
                                            total_extra);
                grant += share;
                if (share < extra)
                    rep[t].flags |= NPU_DBA_REP_BUDGET_CAP;
            }
            if (grant > rep[t].demand_bytes) {
                grant = rep[t].demand_bytes;
                rep[t].flags |= NPU_DBA_REP_BUDGET_CAP;
            }
            rep[t].grant_bytes = grant;
            total_grant += grant;
        }
    }

    if (ctrl) {
        ctrl->seq = seq;
        ctrl->active_tconts = active;
        ctrl->total_demand = total_demand > UINT32_MAX ? UINT32_MAX : (uint32_t)total_demand;
        ctrl->total_grant = total_grant > UINT32_MAX ? UINT32_MAX : (uint32_t)total_grant;
        ctrl->lmg_free = lmg_free;
        ctrl->flags = (hw_valid ? 1u : 0u) | (any_wl ? 0u : 2u);
    }
    (void)scale_extra;
    return active;
}
