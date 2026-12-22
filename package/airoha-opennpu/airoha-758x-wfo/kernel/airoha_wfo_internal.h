/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AIROHA_WFO_INTERNAL_H
#define AIROHA_WFO_INTERNAL_H

#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/io.h>
#include "wfo_protocol.h"
#include "wfo_layout.h"

#define AIROHA_WFO_WCID_MAX 1024

struct airoha_wfo_dev {
    void __iomem *base;
    spinlock_t lock;
    s16 sta_map[AIROHA_WFO_WCID_MAX];
    u32 tx_seq;
    u32 rx_seq;
    u32 ap_vlan_rejects;
};

extern struct airoha_wfo_dev *airoha_wfo_g;

int airoha_wfo_ready(struct airoha_wfo_dev *w);
void wfo_read_site(struct airoha_wfo_dev *w, unsigned int idx,
                   struct npu_wfo_site *out);
void wfo_store_site(struct airoha_wfo_dev *w, unsigned int idx,
                    const struct npu_wfo_site *in);

#endif /* AIROHA_WFO_INTERNAL_H */
