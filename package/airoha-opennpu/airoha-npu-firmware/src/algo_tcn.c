/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Pure-integer fixed-point Q16/Q15 1D-TCN congestion forecaster, online
 * L2-anchored SGD fine-tuner, and 3-layer CBF safety shield.
 *
 * Host-compilable with gcc -std=c11 -Wall -Wextra -Werror and bare-metal
 * RV32IMAC (-ffreestanding -nostdlib) without floating-point or libm.
 */
#include "algo_tcn.h"

/* Exact Q16 quantization (round(v * 65536)) of the 362 pretrained parameters. */
static const struct npu_tcn_weights_q16 NPU_TCN_BASE_WEIGHTS_Q16 = {
    .w1 = {
         -34526,   17052,    3733,    1965,    5322,  -32420,   22051,  -12569,
         -14765,   32494,  -24541,  -11843,    -606,   -6506,  -14879,  -20644,
          -1137,     304,     848,  -34734,   11065,  -18443,  -14220,   20390,
          -4474,     697,   -5474,    -807,   -7687,   41618,   24821,    2634,
          -3983,   23628,   19741,   -4257,   25878,  -12375,   19628,   10900,
          -2130,   -9068,   36118,   -5002,  -25126,    -273,  -17725,    1955,
           9554,  -16337,   13870,   31368,   21729,   11860,   -4858,   53624,
          22971,   16062,   19411,    4868,   11627,    -676,    3230,  -17386,
          39749,   21623,    8350,    5745,   21645,   -5111,  -33114,    1137,
           8362,  -26871,  -10266,   14670,  -12687,    9181,     223,     656,
         -11478,   21622,  -20697,   -4935,   13879,  -22460,   30115,  -12917,
         -23214,    4771,   31500,   31955,   17101,   19861,   47047,   25779,
          25973,   20855,    9788,   32263,   39133,    9825,  -19629,   10370,
           3035,   -5422,   -2549,    9459,    5119,   45916,   31803,   24558,
          16885,   12510,  -13475,    6757,  -31002,   31723,   -8622,  -32920
    },
    .b1 = {
           2055,   -3535,   -2844,     210,   34333,   -4700,    8729,   -5599
    },
    .w2 = {
          13018,   14005,    7008,  -18327,   22395,  -11991,   24092,    5389,
         -14084,    4062,    4034,    9306,   -4107,    6052,   10802,     715,
           8062,  -13362,  -16334,    2815,  -32437,    3491,    3737,  -14742,
            661,   -8576,  -18384,   -4028,   13975,    3797,   -4042,  -39748,
          -8697,  -21072,    8551,   -7765,   21302,   16123,   28753,   -4192,
          -3821,  -11579,    1107,     663,   20694,     808,    6147,   13460,
           8545,   -6860,    3847,   17672,   -1891,  -12021,   -2497,  -25659,
          13188,   -2949,    7713,   -7458,  -15882,  -11687,   -9370,   10384,
          25285,   -3161,  -17089,   -8748,   26471,  -12684,    5790,   -9590,
         -12298,    8539,    8067,    1257,    1783,   12819,   -2524,  -11819,
           5781,  -17782,  -11814,   10830,   29616,    8198,    9083,  -14339,
           1564,  -14333,   29831,   13079,   -1437,   52756,   21205,    -225,
           3920,  -21587,    8639,    6992,   -7162,    1997,  -28769,   -1568,
          -3516,  -24388,   14493,   -7078,    3115,    9957,  -13948,   28221,
          19076,   16231,  -11037,   10058,   25782,  -10031,   -4044,    9550,
           4644,    -978,  -26117,   10628,  -25557,   -6546,  -31440,     891,
          15725,   10280,    3565,    8351,   17267,   27360,   18738,   12285,
          -7196,   15494,  -52282,   11174,   52807,  -18513,   23190,   -9488,
          25611,    2302,   23627,  -16969,   23954,   13752,   24121,    -868,
          12877,   40741,   36852,  -18583,   -1124,   -3664,    5043,   18676,
          26057,   16726,   24784,   17088,    5364,    3103,    -614,    8162,
          17709,   -7634,    3440,   12000,    8798,   12309,  -23327,   10436,
          20959,    1213,    -515,   -4844,   14957,  -15885,    4362,   11042,
          13341,   -2764,    6062,  -11771,  -30988,  -15325,   12241,  -13893
    },
    .b2 = {
          -3369,   34222,   -5430,    -913,   18812,   27400,  -18813,   13166
    },
    .wh = {
          23231,  -25237,    9863,  -16405,  -12093,  -35636,   27989,  -22647,
          19135,   -1445,   14630,   56529,  -35465,  -59668,   22351,   -8542,
           -937,   36970,  -30303,    8330,   19163,   12048,  -36764,    5713,
          -6425,   48201,    1807,   16539,   13368,   41930,  -65248,   16428
    },
    .bh = {
         -26031,   28329
    }
};

/* 33-point piecewise-linear sigmoid LUT over z in [-8.0, +8.0], step 0.5 (Q15). */
static const uint16_t NPU_TCN_SIGMOID_LUT_Q15[33] = {
       11,    18,    30,    49,    81,   133,   219,   360,   589,   961,  1554,
     2486,  3906,  5978,  8813, 12371, 16384, 20397, 23955, 26790, 28862, 30282,
    31214, 31807, 32179, 32408, 32549, 32635, 32687, 32719, 32738, 32750, 32757
};

static inline int32_t tcn_clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline uint16_t tcn_clamp_q15(uint32_t v)
{
    return (v > NPU_TCN_Q15_ONE) ? (uint16_t)NPU_TCN_Q15_ONE : (uint16_t)v;
}

static inline int32_t tcn_mul_q16(int32_t a, int32_t b)
{
    int64_t p = (int64_t)a * (int64_t)b;

    return (int32_t)(p >> NPU_TCN_Q16_SHIFT);
}

static inline int32_t tcn_mul_q16_round(int32_t a, int32_t b)
{
    int64_t p = (int64_t)a * (int64_t)b;

    if (p >= 0)
        p += (1LL << (NPU_TCN_Q16_SHIFT - 1u));
    else
        p -= (1LL << (NPU_TCN_Q16_SHIFT - 1u));
    return (int32_t)(p / (int64_t)NPU_TCN_Q16_ONE);
}

static void tcn_zero_mem(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;

    while (n--)
        *p++ = 0u;
}

static void tcn_copy_mem(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n--)
        *d++ = *s++;
}

uint16_t npu_tcn_sigmoid_q16_to_q15(int32_t z_q16)
{
    uint32_t u, idx, frac;
    int32_t y0, y1, interp;

    if (z_q16 <= -(8 * NPU_TCN_Q16_ONE))
        return NPU_TCN_SIGMOID_LUT_Q15[0];
    if (z_q16 >= (8 * NPU_TCN_Q16_ONE))
        return NPU_TCN_SIGMOID_LUT_Q15[32];

    u = (uint32_t)(z_q16 + (8 * NPU_TCN_Q16_ONE));
    idx = u >> 15;
    if (idx >= 32u)
        return NPU_TCN_SIGMOID_LUT_Q15[32];
    frac = u & 0x7FFFu;
    y0 = (int32_t)NPU_TCN_SIGMOID_LUT_Q15[idx];
    y1 = (int32_t)NPU_TCN_SIGMOID_LUT_Q15[idx + 1u];
    interp = y0 + (int32_t)(((int64_t)(y1 - y0) * (int64_t)frac) >> 15);
    return tcn_clamp_q15((uint32_t)(interp < 0 ? 0 : interp));
}

void npu_tcn_load_base_weights(struct npu_tcn_weights_q16 *dst)
{
    if (!dst)
        return;
    tcn_copy_mem(dst, &NPU_TCN_BASE_WEIGHTS_Q16, sizeof(*dst));
}

void npu_tcn_engine_init(struct npu_tcn_engine *eng)
{
    if (!eng)
        return;
    tcn_zero_mem(eng, sizeof(*eng));
    npu_tcn_load_base_weights(&eng->w[0]);
    npu_tcn_load_base_weights(&eng->w[1]);
    eng->active_bank = 0u;
    eng->rng_seed = 0x9E3779B9u;
}

int npu_tcn_weights_valid(const struct npu_tcn_weights_q16 *w)
{
    const int32_t *p;
    size_t i, n;

    if (!w)
        return 0;
    p = (const int32_t *)w;
    n = sizeof(*w) / sizeof(int32_t);
    for (i = 0u; i < n; i++) {
        if (p[i] < -NPU_TCN_WEIGHT_MAX_Q16 || p[i] > NPU_TCN_WEIGHT_MAX_Q16)
            return 0;
    }
    return 1;
}

void npu_tcn_pad_sequence(const uint16_t in_x[][NPU_TCN_IN_CH], uint32_t seq_len,
                          uint16_t out_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH])
{
    uint32_t t, c, pad;

    if (seq_len == 0u) {
        tcn_zero_mem(out_x, NPU_TCN_SEQ_LEN * NPU_TCN_IN_CH * sizeof(uint16_t));
        return;
    }
    if (seq_len > NPU_TCN_SEQ_LEN)
        seq_len = NPU_TCN_SEQ_LEN;
    pad = NPU_TCN_SEQ_LEN - seq_len;

    for (t = 0u; t < pad; t++) {
        for (c = 0u; c < NPU_TCN_IN_CH; c++)
            out_x[t][c] = tcn_clamp_q15(in_x[0][c]);
    }
    for (t = 0u; t < seq_len; t++) {
        for (c = 0u; c < NPU_TCN_IN_CH; c++)
            out_x[pad + t][c] = tcn_clamp_q15(in_x[t][c]);
    }
}

void npu_tcn_forward_q16(const struct npu_tcn_weights_q16 *w,
                         const uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                         struct npu_tcn_cache_q16 *c)
{
    uint32_t t, oc, ic, k, ch, o, i;

    /* Layer 1: Causal Conv1d(5 -> 8, k=3, dilation=1) + ReLU */
    for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
        for (oc = 0u; oc < NPU_TCN_H1_CH; oc++) {
            int64_t acc = ((int64_t)w->b1[oc]) << NPU_TCN_Q16_SHIFT;

            for (k = 0u; k < NPU_TCN_KERNEL; k++) {
                if (t >= k) {
                    uint32_t tt = t - k;

                    for (ic = 0u; ic < NPU_TCN_IN_CH; ic++) {
                        int32_t wv = w->w1[(oc * NPU_TCN_IN_CH + ic) * NPU_TCN_KERNEL + k];
                        int32_t xv = ((int32_t)x_q15[tt][ic]) << 1; /* Q15 -> Q16 */

                        acc += (int64_t)wv * (int64_t)xv;
                    }
                }
            }
            {
                int32_t s = (int32_t)(acc >> NPU_TCN_Q16_SHIFT);

                c->h1[t][oc] = (s > 0) ? tcn_clamp32(s, 0, NPU_TCN_ACT_MAX_Q16) : 0;
            }
        }
    }

    /* Layer 2: Causal Dilated Conv1d(8 -> 8, k=3, dilation=2) + ReLU */
    for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
        for (oc = 0u; oc < NPU_TCN_H2_CH; oc++) {
            int64_t acc = ((int64_t)w->b2[oc]) << NPU_TCN_Q16_SHIFT;

            for (k = 0u; k < NPU_TCN_KERNEL; k++) {
                uint32_t off = k * 2u;

                if (t >= off) {
                    uint32_t tt = t - off;

                    for (ic = 0u; ic < NPU_TCN_H1_CH; ic++) {
                        int32_t wv = w->w2[(oc * NPU_TCN_H1_CH + ic) * NPU_TCN_KERNEL + k];
                        int32_t hv = c->h1[tt][ic];

                        acc += (int64_t)wv * (int64_t)hv;
                    }
                }
            }
            {
                int32_t s = (int32_t)(acc >> NPU_TCN_Q16_SHIFT);

                c->h2[t][oc] = (s > 0) ? tcn_clamp32(s, 0, NPU_TCN_ACT_MAX_Q16) : 0;
            }
        }
    }

    /* Global Avg + Max Pool -> 16-dim feature (SEQ_LEN == 16 -> exact >> 4) */
    for (ch = 0u; ch < NPU_TCN_H2_CH; ch++) {
        int64_t sum = 0;
        int32_t mx = -1;
        uint8_t mi = 0u;

        for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
            int32_t v = c->h2[t][ch];

            sum += (int64_t)v;
            if (v > mx) {
                mx = v;
                mi = (uint8_t)t;
            }
        }
        c->pool[ch] = (int32_t)(sum >> 4);
        c->pool[NPU_TCN_H2_CH + ch] = mx;
        c->argmax[ch] = mi;
    }

    /* Linear Head (16 -> 2) + Q15 Sigmoid LUT */
    for (o = 0u; o < NPU_TCN_OUT_CH; o++) {
        int64_t acc = ((int64_t)w->bh[o]) << NPU_TCN_Q16_SHIFT;

        for (i = 0u; i < NPU_TCN_H2_CH * 2u; i++) {
            int32_t wv = w->wh[o * (NPU_TCN_H2_CH * 2u) + i];

            acc += (int64_t)wv * (int64_t)c->pool[i];
        }
        c->y_q15[o] = npu_tcn_sigmoid_q16_to_q15((int32_t)(acc >> NPU_TCN_Q16_SHIFT));
    }
}

void npu_tcn_sgd_step_q16(struct npu_tcn_weights_q16 *w,
                          const struct npu_tcn_sample_q15 *smp,
                          int32_t lr_q16, int32_t l2_q16,
                          struct npu_tcn_sgd_scratch *sc)
{
    struct npu_tcn_cache_q16 *c = &sc->cache;
    int32_t dy[NPU_TCN_OUT_CH];
    uint32_t o, i, ch, t, oc, ic, k;

    npu_tcn_forward_q16(w, smp->x_q15, c);

    for (o = 0u; o < NPU_TCN_OUT_CH; o++) {
        int32_t y_q16 = ((int32_t)c->y_q15[o]) << 1;
        int32_t tgt_q16 = ((int32_t)smp->y_q15[o]) << 1;
        int32_t err = y_q16 - tgt_q16;
        int32_t sig_d = tcn_mul_q16(y_q16, NPU_TCN_Q16_ONE - y_q16);

        dy[o] = tcn_clamp32(tcn_mul_q16(err, sig_d),
                            -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
    }

    tcn_zero_mem(sc->dpool, sizeof(sc->dpool));
    for (o = 0u; o < NPU_TCN_OUT_CH; o++) {
        int32_t g_bh = dy[o] + tcn_mul_q16(l2_q16,
                                           w->bh[o] - NPU_TCN_BASE_WEIGHTS_Q16.bh[o]);

        g_bh = tcn_clamp32(g_bh, -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
        w->bh[o] -= tcn_mul_q16_round(lr_q16, g_bh);

        for (i = 0u; i < NPU_TCN_H2_CH * 2u; i++) {
            uint32_t idx = o * (NPU_TCN_H2_CH * 2u) + i;
            int32_t g;

            sc->dpool[i] += tcn_mul_q16(w->wh[idx], dy[o]);
            g = tcn_mul_q16(dy[o], c->pool[i]) +
                tcn_mul_q16(l2_q16, w->wh[idx] - NPU_TCN_BASE_WEIGHTS_Q16.wh[idx]);
            g = tcn_clamp32(g, -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
            w->wh[idx] -= tcn_mul_q16_round(lr_q16, g);
        }
    }

    for (ch = 0u; ch < NPU_TCN_H2_CH; ch++) {
        int32_t gavg = sc->dpool[ch] >> 4;

        for (t = 0u; t < NPU_TCN_SEQ_LEN; t++)
            sc->dh2[t][ch] = gavg;
        sc->dh2[c->argmax[ch]][ch] += sc->dpool[NPU_TCN_H2_CH + ch];
        for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
            if (c->h2[t][ch] <= 0)
                sc->dh2[t][ch] = 0;
        }
    }

    tcn_zero_mem(sc->dh1, sizeof(sc->dh1));
    for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
        for (oc = 0u; oc < NPU_TCN_H2_CH; oc++) {
            int32_t g = sc->dh2[t][oc];
            int32_t gb;

            if (g == 0)
                continue;
            gb = g + tcn_mul_q16(l2_q16, w->b2[oc] - NPU_TCN_BASE_WEIGHTS_Q16.b2[oc]);
            gb = tcn_clamp32(gb, -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
            w->b2[oc] -= tcn_mul_q16_round(lr_q16, gb);

            for (k = 0u; k < NPU_TCN_KERNEL; k++) {
                uint32_t off = k * 2u;

                if (t >= off) {
                    uint32_t tt = t - off;

                    for (ic = 0u; ic < NPU_TCN_H1_CH; ic++) {
                        uint32_t idx = (oc * NPU_TCN_H1_CH + ic) * NPU_TCN_KERNEL + k;
                        int32_t gw;

                        sc->dh1[tt][ic] += tcn_mul_q16(w->w2[idx], g);
                        gw = tcn_mul_q16(g, c->h1[tt][ic]) +
                             tcn_mul_q16(l2_q16,
                                         w->w2[idx] - NPU_TCN_BASE_WEIGHTS_Q16.w2[idx]);
                        gw = tcn_clamp32(gw, -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
                        w->w2[idx] -= tcn_mul_q16_round(lr_q16, gw);
                    }
                }
            }
        }
    }

    for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
        for (oc = 0u; oc < NPU_TCN_H1_CH; oc++) {
            int32_t g, gb;

            if (c->h1[t][oc] <= 0)
                continue;
            g = sc->dh1[t][oc];
            if (g == 0)
                continue;
            gb = g + tcn_mul_q16(l2_q16, w->b1[oc] - NPU_TCN_BASE_WEIGHTS_Q16.b1[oc]);
            gb = tcn_clamp32(gb, -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
            w->b1[oc] -= tcn_mul_q16_round(lr_q16, gb);

            for (k = 0u; k < NPU_TCN_KERNEL; k++) {
                if (t >= k) {
                    uint32_t tt = t - k;

                    for (ic = 0u; ic < NPU_TCN_IN_CH; ic++) {
                        uint32_t idx = (oc * NPU_TCN_IN_CH + ic) * NPU_TCN_KERNEL + k;
                        int32_t xv = ((int32_t)smp->x_q15[tt][ic]) << 1;
                        int32_t gw = tcn_mul_q16(g, xv) +
                                     tcn_mul_q16(l2_q16,
                                                 w->w1[idx] - NPU_TCN_BASE_WEIGHTS_Q16.w1[idx]);

                        gw = tcn_clamp32(gw, -NPU_TCN_Q16_ONE, NPU_TCN_Q16_ONE);
                        w->w1[idx] -= tcn_mul_q16_round(lr_q16, gw);
                    }
                }
            }
        }
    }
}

void npu_tcn_observe_q15(struct npu_tcn_engine *eng,
                         const uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                         uint16_t lbl_risk_q15, uint16_t lbl_stab_q15,
                         int write_ring)
{
    uint32_t bank = eng->active_bank & 1u;
    int32_t e0, e1;
    uint32_t err;

    lbl_risk_q15 = tcn_clamp_q15(lbl_risk_q15);
    lbl_stab_q15 = tcn_clamp_q15(lbl_stab_q15);

    npu_tcn_forward_q16(&eng->w[bank], x_q15, &eng->infer_cache);

    e0 = (int32_t)eng->infer_cache.y_q15[0] - (int32_t)lbl_risk_q15;
    e1 = (int32_t)eng->infer_cache.y_q15[1] - (int32_t)lbl_stab_q15;
    if (e0 < 0) e0 = -e0;
    if (e1 < 0) e1 = -e1;
    err = (uint32_t)(e0 + e1) >> 1;

    if (eng->mae_count == 0u)
        eng->rolling_mae_q15 = err;
    else
        eng->rolling_mae_q15 = (eng->rolling_mae_q15 * 85u + err * 15u + 50u) / 100u;

    if (eng->mae_count < 1000000u)
        eng->mae_count++;

    if (eng->mae_count >= NPU_TCN_CBF_MIN_OBS &&
        eng->rolling_mae_q15 > NPU_TCN_CBF_TRIP_Q15)
        eng->breaker_tripped = 1u;
    else if (eng->breaker_tripped &&
             eng->rolling_mae_q15 < NPU_TCN_CBF_RECOV_Q15)
        eng->breaker_tripped = 0u;

    if (write_ring) {
        struct npu_tcn_sample_q15 *slot = &eng->ring[eng->ring_head];

        tcn_copy_mem(slot->x_q15, x_q15, sizeof(slot->x_q15));
        slot->y_q15[0] = lbl_risk_q15;
        slot->y_q15[1] = lbl_stab_q15;
        eng->ring_head = (eng->ring_head + 1u) % NPU_TCN_RING_CAP;
        if (eng->ring_count < NPU_TCN_RING_CAP)
            eng->ring_count++;
    }
}

void npu_tcn_predict_cbf(const struct npu_tcn_weights_q16 *w,
                         uint32_t breaker_tripped,
                         const uint16_t x_q15[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                         uint16_t base_weight,
                         struct npu_tcn_cache_q16 *cache,
                         struct npu_tcn_pred_q16 *out)
{
    int32_t raw_factor_q16;
    uint32_t bw, ew;

    npu_tcn_forward_q16(w, x_q15, cache);

    out->risk_q15 = tcn_clamp_q15(cache->y_q15[0]);
    out->stability_q15 = tcn_clamp_q15(cache->y_q15[1]);
    out->breaker_tripped = breaker_tripped ? 1u : 0u;
    out->formula_fallback = breaker_tripped ? 1u : 0u;

    if (!breaker_tripped) {
        /* pressure = 0.70 * risk + 0.30 * (1 - stability); factor = 1.25 - 1.15 * pressure */
        int32_t risk_q16 = ((int32_t)out->risk_q15) << 1;
        int32_t inv_stab_q16 = NPU_TCN_Q16_ONE - (((int32_t)out->stability_q15) << 1);
        int32_t pressure_q16 = (risk_q16 * 70 + inv_stab_q16 * 30 + 50) / 100;

        raw_factor_q16 = 81920 - tcn_mul_q16(75366, pressure_q16);
    } else {
        /* CBF Circuit Breaker fallback: 1.0 - 0.50 * drtt - 0.50 * loss */
        int32_t drtt_q15 = (int32_t)tcn_clamp_q15(x_q15[NPU_TCN_SEQ_LEN - 1u][2]);
        int32_t loss_q15 = (int32_t)tcn_clamp_q15(x_q15[NPU_TCN_SEQ_LEN - 1u][4]);

        raw_factor_q16 = NPU_TCN_Q16_ONE - drtt_q15 - loss_q15;
    }

    raw_factor_q16 = tcn_clamp32(raw_factor_q16,
                                 NPU_TCN_CBF_MIN_Q16, NPU_TCN_CBF_MAX_Q16);
    out->factor_q16 = (uint32_t)raw_factor_q16;

    bw = base_weight;
    if (bw < 1u)
        bw = 1u;
    if (bw > 100u)
        bw = 100u;
    ew = (uint32_t)(((uint64_t)bw * (uint64_t)out->factor_q16 + 32768ULL) >> 16);
    if (ew < 1u)
        ew = 1u;
    if (ew > 100u)
        ew = 100u;
    out->eff_weight = (uint16_t)ew;
}

void npu_tcn_build_selftest_inputs(uint16_t idle_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH],
                                   uint16_t cong_x[NPU_TCN_SEQ_LEN][NPU_TCN_IN_CH])
{
    uint32_t t;

    for (t = 0u; t < NPU_TCN_SEQ_LEN; t++) {
        /* Exact Q15 equivalents of mwan-tcn.c selftest trajectories. */
        idle_x[t][0] = 1638u; /* 0.05 */
        idle_x[t][1] = 655u;  /* 0.02 */
        idle_x[t][2] = 328u;  /* 0.01 */
        idle_x[t][3] = 328u;  /* 0.01 */
        idle_x[t][4] = 0u;    /* 0.00 */

        cong_x[t][0] = tcn_clamp_q15(6554u + 1638u * t); /* 0.20 + 0.05*t */
        cong_x[t][1] = tcn_clamp_q15(6554u + 1638u * t);
        cong_x[t][2] = tcn_clamp_q15(1638u + 1638u * t); /* 0.05 + 0.05*t */
        cong_x[t][3] = tcn_clamp_q15(1638u + 983u * t);  /* 0.05 + 0.03*t */
        cong_x[t][4] = (t > 10u) ? tcn_clamp_q15(655u * (t - 10u)) : 0u;
    }
}
