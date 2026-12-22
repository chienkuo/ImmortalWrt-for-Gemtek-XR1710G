/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Per-station queue limit and CoDel drop decision for the WFO plugin.
 * Queue depth q is sent - done: the firmware counts admitted frames and the
 * host/hook reports tx-done completions.  Small frames are exempt from AQM
 * drops but still count toward the hard limit, matching the documented
 * clean-room station-queue semantics (ClankerNPU docs/sta-qlimit.md).
 */
#include "algo_wfo.h"

static uint32_t wfo_isqrt32(uint32_t x)
{
    uint32_t res = 0;
    uint32_t bit = 1u << 30;

    while (bit > x)
        bit >>= 2;
    while (bit) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

void npu_wfo_site_reset_state(struct npu_wfo_site *site)
{
    if (!site)
        return;
    site->first_above_us = 0;
    site->drop_next_us = 0;
    site->count = 0;
    site->dropping = 0;
    site->above = 0;
    site->oldest_us = 0;
    site->sent = 0;
    site->done = 0;
    site->limit_drops = 0;
    site->aqm_drops = 0;
    site->last_drop_us = 0;
}

int npu_wfo_site_decide(struct npu_wfo_site *site, uint32_t len, uint32_t now_us)
{
    uint32_t q;
    uint32_t interval;
    int above = 0;

    if (!site || !site->valid || !(site->flags & WFO_SITE_F_VALID))
        return WFO_DECIDE_PASS;
    q = site->sent >= site->done ? site->sent - site->done : 0u;
    if (q == 0u) {
        site->oldest_us = 0u;
        site->first_above_us = 0u;
        site->dropping = 0u;
        site->count = 0u;
        site->above = 0u;
        return WFO_DECIDE_PASS;
    }
    if ((site->flags & WFO_SITE_F_LIMIT_EN) && site->limit_frames &&
        q >= site->limit_frames) {
        site->limit_drops++;
        return WFO_DECIDE_DROP_LIMIT;
    }
    if ((site->flags & WFO_SITE_F_DELAY_EN) && site->delay_us &&
        site->oldest_us && q >= site->min_q &&
        (int32_t)(now_us - site->oldest_us) >= (int32_t)site->delay_us)
        above = 1;
    if ((site->flags & WFO_SITE_F_TARGET_EN) && site->target_frames &&
        q >= site->target_frames)
        above = 1;
    if (!above) {
        site->first_above_us = 0u;
        site->dropping = 0u;
        site->count = 0u;
        site->above = 0u;
        return WFO_DECIDE_PASS;
    }
    site->above = 1u;
    interval = site->interval_us ? site->interval_us : 100000u;
    if (site->first_above_us == 0u)
        site->first_above_us = now_us + interval;
    if ((int32_t)(now_us - site->first_above_us) < 0)
        return WFO_DECIDE_PASS;
    if (!site->dropping) {
        site->dropping = 1u;
        site->count = 1u;
        site->drop_next_us = now_us + interval;
        return WFO_DECIDE_PASS;
    }
    if ((int32_t)(now_us - site->drop_next_us) < 0)
        return WFO_DECIDE_PASS;
    if (site->small_len && len <= site->small_len)
        return WFO_DECIDE_PASS;
    site->count++;
    site->aqm_drops++;
    site->last_drop_us = now_us;
    {
        uint32_t root = wfo_isqrt32(site->count);

        site->drop_next_us = now_us + interval / (root ? root : 1u);
    }
    return WFO_DECIDE_DROP_AQM;
}

int npu_wfo_tx_coalesce_check(const struct npu_wfo_ctrl *ctrl)
{
    if (!ctrl || ctrl->magic != WFO_CTRL_MAGIC || ctrl->version != WFO_PROTO_VERSION)
        return -1;
    return 0;
}

uint32_t npu_wfo_iftype_check(uint32_t iftype, uint32_t sta_flags)
{
    if (iftype == WFO_IFTYPE_AP_VLAN || (sta_flags & WFO_STA_F_AP_VLAN))
        return WFO_ERR_AP_VLAN;
    return WFO_ERR_OK;
}

static int wfo_is_pow2(uint32_t v)
{
    return v != 0u && (v & (v - 1u)) == 0u;
}

void npu_wfo_ba_init(struct wfo_ba_table *tbl)
{
    uint32_t i;

    if (!tbl)
        return;
    tbl->active = 0u;
    tbl->add_ok = 0u;
    tbl->add_err = 0u;
    tbl->del_ok = 0u;
    tbl->flush_count = 0u;
    tbl->dup_rejects = 0u;
    tbl->full_rejects = 0u;
    tbl->reserved = 0u;
    for (i = 0u; i < WFO_BA_MAX_SESSIONS; i++) {
        tbl->entries[i].wcid = 0u;
        tbl->entries[i].tid = 0u;
        tbl->entries[i].ssn = 0u;
        tbl->entries[i].win_size = 0u;
        tbl->entries[i].valid = 0u;
        tbl->entries[i].mode = 0u;
        tbl->entries[i].flags = 0u;
        tbl->entries[i].rx_frames = 0u;
        tbl->entries[i].rx_oob = 0u;
        tbl->entries[i].last_seq = 0u;
    }
}

uint32_t npu_wfo_ba_add(struct wfo_ba_table *tbl,
                        const struct wfo_ba_session_op *op)
{
    uint32_t i;
    int free_idx = -1;

    if (!tbl || !op)
        return WFO_ERR_EINVAL;
    if (op->wcid > WFO_BA_MAX_WCID || op->tid > WFO_BA_MAX_TID ||
        op->ssn >= WFO_BA_SEQ_MOD || op->win_size == 0u ||
        op->win_size > WFO_BA_MAX_WIN_SIZE || !wfo_is_pow2(op->win_size) ||
        (op->mode != WFO_BA_MODE_BA_REORDER && op->mode != WFO_BA_MODE_RRO)) {
        tbl->add_err++;
        return WFO_ERR_EINVAL;
    }
    for (i = 0u; i < WFO_BA_MAX_SESSIONS; i++) {
        if (tbl->entries[i].valid) {
            if (tbl->entries[i].wcid == (uint16_t)op->wcid &&
                tbl->entries[i].tid == (uint16_t)op->tid) {
                tbl->dup_rejects++;
                tbl->add_err++;
                return WFO_ERR_EXIST;
            }
        } else if (free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx < 0) {
        tbl->full_rejects++;
        tbl->add_err++;
        return WFO_ERR_FULL;
    }
    {
        struct wfo_ba_session_entry *e = &tbl->entries[free_idx];

        e->wcid = (uint16_t)op->wcid;
        e->tid = (uint16_t)op->tid;
        e->ssn = (uint16_t)op->ssn;
        e->win_size = (uint16_t)op->win_size;
        e->valid = 1u;
        e->mode = (uint8_t)op->mode;
        e->flags = (uint16_t)(op->flags | WFO_BA_F_VALID);
        e->rx_frames = 0u;
        e->rx_oob = 0u;
        e->last_seq = op->ssn;
    }
    tbl->active++;
    tbl->add_ok++;
    return WFO_ERR_OK;
}

uint32_t npu_wfo_ba_del(struct wfo_ba_table *tbl, uint32_t wcid, uint32_t tid)
{
    uint32_t i;

    if (!tbl || wcid > WFO_BA_MAX_WCID || tid > WFO_BA_MAX_TID)
        return WFO_ERR_EINVAL;
    for (i = 0u; i < WFO_BA_MAX_SESSIONS; i++) {
        struct wfo_ba_session_entry *e = &tbl->entries[i];

        if (e->valid && e->wcid == (uint16_t)wcid && e->tid == (uint16_t)tid) {
            e->valid = 0u;
            e->flags = 0u;
            e->rx_frames = 0u;
            e->rx_oob = 0u;
            e->last_seq = 0u;
            if (tbl->active)
                tbl->active--;
            tbl->del_ok++;
            return WFO_ERR_OK;
        }
    }
    return WFO_ERR_ENOENT;
}

uint32_t npu_wfo_ba_flush(struct wfo_ba_table *tbl, uint32_t wcid)
{
    uint32_t i;
    uint32_t flushed = 0u;

    if (!tbl)
        return 0u;
    for (i = 0u; i < WFO_BA_MAX_SESSIONS; i++) {
        struct wfo_ba_session_entry *e = &tbl->entries[i];

        if (!e->valid)
            continue;
        if (wcid == WFO_BA_FLUSH_ALL || e->wcid == (uint16_t)wcid) {
            e->valid = 0u;
            e->flags = 0u;
            e->rx_frames = 0u;
            e->rx_oob = 0u;
            e->last_seq = 0u;
            if (tbl->active)
                tbl->active--;
            flushed++;
        }
    }
    tbl->flush_count++;
    return flushed;
}

uint32_t npu_wfo_ba_lookup(const struct wfo_ba_table *tbl,
                           uint32_t wcid, uint32_t tid,
                           struct wfo_ba_session_entry *out)
{
    uint32_t i;

    if (!tbl || wcid > WFO_BA_MAX_WCID || tid > WFO_BA_MAX_TID)
        return WFO_ERR_EINVAL;
    for (i = 0u; i < WFO_BA_MAX_SESSIONS; i++) {
        const struct wfo_ba_session_entry *e = &tbl->entries[i];

        if (e->valid && e->wcid == (uint16_t)wcid && e->tid == (uint16_t)tid) {
            if (out)
                *out = *e;
            return WFO_ERR_OK;
        }
    }
    return WFO_ERR_ENOENT;
}

uint32_t npu_wfo_ba_record_rx(struct wfo_ba_table *tbl,
                              uint32_t wcid, uint32_t tid, uint32_t seq)
{
    uint32_t i;

    if (!tbl || wcid > WFO_BA_MAX_WCID || tid > WFO_BA_MAX_TID ||
        seq >= WFO_BA_SEQ_MOD)
        return WFO_ERR_EINVAL;
    for (i = 0u; i < WFO_BA_MAX_SESSIONS; i++) {
        struct wfo_ba_session_entry *e = &tbl->entries[i];

        if (e->valid && e->wcid == (uint16_t)wcid && e->tid == (uint16_t)tid) {
            uint32_t dist = (seq - (uint32_t)e->ssn) & (WFO_BA_SEQ_MOD - 1u);

            e->rx_frames++;
            e->last_seq = seq;
            if (dist >= (uint32_t)e->win_size)
                e->rx_oob++;
            return WFO_ERR_OK;
        }
    }
    return WFO_ERR_ENOENT;
}
