/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Pure-integer fixed-point Q16/Q15 1D-TCN congestion forecaster, online
 * L2-anchored SGD fine-tuner, and 3-layer CBF safety shield for OpenNPU RV32.
 *
 * Zero floating-point / libm dependencies (-nostdlib freestanding C11).
 * Matches the 362-parameter architecture and pretrained weights of
 * airoha-toys/src/mwan-tcn.c within < 0.01 MAE.
 */
#ifndef ALGO_TCN_H
#define ALGO_TCN_H

#include <stdint.h>
#include <stddef.h>
#include "airoha_npu_mbox.h"

#define NPU_TCN_SEQ_LEN         16u
#define NPU_TCN_IN_CH           5u
#define NPU_TCN_H1_CH           8u
#define NPU_TCN_H2_CH           8u
#define NPU_TCN_KERNEL          3u
#define NPU_TCN_OUT_CH          2u
#define NPU_TCN_RING_CAP        512u
#define NPU_TCN_PARAM_COUNT     362u

#define NPU_TCN_Q15_SHIFT       15u
#define NPU_TCN_Q15_ONE         32768u
#define NPU_TCN_Q16_SHIFT       16u
#define NPU_TCN_Q16_ONE         65536
#define NPU_TCN_WEIGHT_MAX_Q16  (20 * NPU_TCN_Q16_ONE)
#define NPU_TCN_ACT_MAX_Q16     (16 * NPU_TCN_Q16_ONE)

/* Default SGD hyperparameters in Q16: lr = 0.004, l2_anchor = 0.02 */
#define NPU_TCN_DEFAULT_LR_Q16  262
#define NPU_TCN_DEFAULT_L2_Q16  1311
#define NPU_TCN_TRAIN_MIN_RING  16u
#define NPU_TCN_TRAIN_BATCH     12u
#define NPU_TCN_STEPS_PER_SLICE 2u

/* 3-layer CBF safety shield constants (Q16 factor / Q15 MAE) */
#define NPU_TCN_CBF_MIN_Q16     16384  /* 0.25 */
#define NPU_TCN_CBF_MAX_Q16     98304  /* 1.50 */
#define NPU_TCN_CBF_TRIP_Q15    9175u  /* 0.28 * 32768 */
#define NPU_TCN_CBF_RECOV_Q15   5964u  /* 0.28 * 0.65 * 32768 */
#define NPU_TCN_CBF_MIN_OBS     20u

struct npu_tcn_weights_q16 {
    int32_t w1[NPU_TCN_H1_CH * NPU_TCN_IN_CH * NPU_TCN_KERNEL]; /* 120 */
    int32_t b1[NPU_TCN_H1_CH];                                   /*   8 */
    int32_t w2[NPU_TCN_H2_CH * NPU_TCN_H1_CH * NPU_TCN_KERNEL]; /* 192 */
    int32_t b2[NPU_TCN_H2_CH];                                   /*   8 */
    int32_t wh[NPU_TCN_OUT_CH * (NPU_TCN_H2_CH * 2u)];           /*  32 */
    int32_t bh[NPU_TCN_OUT_CH];                                  /*   2 */
};

struct npu_tcn_sample_q15 {
    uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH]; /* [0..32768] */
    uint16_t y_q15[NPU_TCN_OUT_CH];                 /* [0..32768] */
};

struct npu_tcn_cache_q16 {
    int32_t  h1[NPU_TCN_SEQ_LEN][NPU_TCN_H1_CH];
    int32_t  h2[NPU_TCN_SEQ_LEN][NPU_TCN_H2_CH];
    int32_t  pool[NPU_TCN_H2_CH * 2u];
    uint8_t  argmax[NPU_TCN_H2_CH];
    uint16_t y_q15[NPU_TCN_OUT_CH];
};

struct npu_tcn_sgd_scratch {
    struct npu_tcn_cache_q16 cache;
    int32_t dh2[NPU_TCN_SEQ_LEN][NPU_TCN_H2_CH];
    int32_t dh1[NPU_TCN_SEQ_LEN][NPU_TCN_H1_CH];
    int32_t dpool[NPU_TCN_H2_CH * 2u];
};

struct npu_tcn_pred_q16 {
    uint16_t risk_q15;
    uint16_t stability_q15;
    uint32_t factor_q16;
    uint16_t eff_weight;
    uint8_t  formula_fallback;
    uint8_t  breaker_tripped;
};

struct npu_tcn_engine {
    /* Double-buffered weights for lock-free concurrent RT infer + BG SGD. */
    struct npu_tcn_weights_q16 w[2];
    volatile uint32_t active_bank;
    volatile uint32_t ring_head;
    volatile uint32_t ring_count;
    volatile uint32_t inferences;
    volatile uint32_t train_steps;
    volatile uint32_t train_batches;
    volatile uint32_t mae_count;
    volatile uint32_t rolling_mae_q15;
    volatile uint32_t breaker_tripped;
    volatile uint32_t rng_seed;

    struct npu_tcn_sample_q15 ring[NPU_TCN_RING_CAP];
    struct npu_tcn_cache_q16 infer_cache;
    struct npu_tcn_sgd_scratch train_scratch;
};

uint16_t npu_tcn_sigmoid_q16_to_q15(int32_t z_q16);
void npu_tcn_load_base_weights(struct npu_tcn_weights_q16 *dst);
void npu_tcn_engine_init(struct npu_tcn_engine *eng);
int  npu_tcn_weights_valid(const struct npu_tcn_weights_q16 *w);

void npu_tcn_pad_sequence(const uint16_t in_x[][NPU_TCN_IN_CH], uint32_t seq_len,
                          uint16_t out_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH]);

void npu_tcn_forward_q16(const struct npu_tcn_weights_q16 *w,
                         const uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                         struct npu_tcn_cache_q16 *c);

void npu_tcn_sgd_step_q16(struct npu_tcn_weights_q16 *w,
                          const struct npu_tcn_sample_q15 *smp,
                          int32_t lr_q16, int32_t l2_q16,
                          struct npu_tcn_sgd_scratch *sc);

void npu_tcn_observe_q15(struct npu_tcn_engine *eng,
                         const uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                         uint16_t lbl_risk_q15, uint16_t lbl_stab_q15,
                         int write_ring);

void npu_tcn_predict_cbf(const struct npu_tcn_weights_q16 *w,
                         uint32_t breaker_tripped,
                         const uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                         uint16_t base_weight,
                         struct npu_tcn_cache_q16 *cache,
                         struct npu_tcn_pred_q16 *out);

void npu_tcn_build_selftest_inputs(uint16_t idle_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                                   uint16_t cong_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH]);

#endif /* ALGO_TCN_H */
