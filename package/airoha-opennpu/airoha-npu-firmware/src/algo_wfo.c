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
