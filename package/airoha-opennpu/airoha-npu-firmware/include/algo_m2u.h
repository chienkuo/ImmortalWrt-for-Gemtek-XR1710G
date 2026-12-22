/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ALGO_M2U_H
#define ALGO_M2U_H

#include <stdint.h>
#include "npu_shared.h"

#define NPU_M2U_OK          0
#define NPU_M2U_ERR_EINVAL  (-1)

/* Rewrite L2 destination MAC, optional existing 802.1Q VID and IPv4 dst. */
int npu_m2u_rewrite_frame(uint8_t *frame, uint32_t len,
                          const struct npu_m2u_sub *sub);
/* True when the entry is active and its group matches. */
int npu_m2u_sub_matches(const struct npu_m2u_sub *sub, uint32_t group_id);

#endif /* ALGO_M2U_H */
