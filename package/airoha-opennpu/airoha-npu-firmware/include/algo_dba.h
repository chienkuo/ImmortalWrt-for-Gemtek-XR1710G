/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ALGO_DBA_H
#define ALGO_DBA_H

#include <stdint.h>
#include "npu_shared.h"

#define NPU_DBA_BUDGET_MAX  (1024u * 1024u)

/*
 * Compute one DBA assistance round from the 32 host waterline entries and
 * the hardware QDMA1 samples:
 *   hw_empty_words[8] holds the eight 32-bit CHNL_QUEUE_EMPTY words (four
 *   channels per word, one byte per channel; bit q = 1 means queue q empty).
 *   hw_valid == 0 when the hardware sample cannot be trusted.
 * Returns the number of active T-CONTs.
 */
uint32_t npu_dba_compute(const struct npu_dba_waterline wl[NPU_DBA_TCONTS],
                         const uint32_t hw_empty_words[8], int hw_valid,
                         uint32_t lmg_free, uint32_t budget_bytes, uint32_t seq,
                         struct npu_dba_report rep[NPU_DBA_TCONTS],
                         struct npu_dba_ctrl *ctrl);

#endif /* ALGO_DBA_H */
