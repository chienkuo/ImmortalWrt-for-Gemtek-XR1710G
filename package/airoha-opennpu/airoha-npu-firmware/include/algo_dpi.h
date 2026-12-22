/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room freestanding L7 DPI parser, domain-suffix rule matcher, and
 * rolling (MAC, group) audit stream aggregator (host-testable, no MMIO).
 */
#ifndef ALGO_DPI_H
#define ALGO_DPI_H

#include <stdint.h>
#include "airoha_npu_mbox.h"

struct npu_dpi_rule {
    uint8_t valid;
    uint8_t grp_id;
    uint8_t cos;
    uint8_t flags;         /* AIROHA_NPU_DPI_RULE_F_* */
    uint8_t len;           /* 1..AIROHA_NPU_DPI_RULE_LEN */
    char    pattern[AIROHA_NPU_DPI_RULE_LEN];
};

struct npu_dpi_bucket {
    uint8_t  active;
    uint8_t  mac[6];
    uint8_t  grp_id;
    uint8_t  l7_proto;
    uint8_t  pad[3];
    uint32_t hits;
    uint32_t last_ts;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
};

struct npu_dpi_ctx {
    struct npu_dpi_rule         rules[AIROHA_NPU_DPI_MAX_RULES];
    struct npu_dpi_bucket       buckets[AIROHA_NPU_DPI_MAX_BUCKETS];
    struct airoha_npu_dpi_stats stats;
};

void npu_dpi_init(struct npu_dpi_ctx *ctx, uint32_t hart_id);
void npu_dpi_reset_stats(struct npu_dpi_ctx *ctx);
void npu_dpi_clear_rules(struct npu_dpi_ctx *ctx);
/* Returns 0 on success, -1 on invalid input, -2 if rule table is full. */
int  npu_dpi_add_rule(struct npu_dpi_ctx *ctx,
                      const struct airoha_npu_dpi_rule_req *req);
const struct npu_dpi_rule *npu_dpi_match_rule(const struct npu_dpi_ctx *ctx,
                                              const char *host,
                                              uint8_t host_len);

int  npu_dpi_parse_tls_sni(const uint8_t *payload, uint16_t len,
                           char *host_out, uint8_t *host_len_out);
int  npu_dpi_parse_http_host(const uint8_t *payload, uint16_t len,
                             char *host_out, uint8_t *host_len_out);
uint8_t npu_dpi_detect_p2p_stun(uint8_t ip_proto, const uint8_t *payload,
                                uint16_t len);

void npu_dpi_audit_ingest(struct npu_dpi_ctx *ctx,
                          const struct airoha_npu_dpi_audit_event *ev);
void npu_dpi_audit_drain(struct npu_dpi_ctx *ctx, uint32_t start_idx,
                         struct airoha_npu_dpi_audit_drain_rsp *rsp);
void npu_dpi_classify_pkt(struct npu_dpi_ctx *ctx,
                          const struct airoha_npu_dpi_pkt_req *req,
                          uint32_t now_sec,
                          struct airoha_npu_dpi_pkt_rsp *rsp);

#endif /* ALGO_DPI_H */
