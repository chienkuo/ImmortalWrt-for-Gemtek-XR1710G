/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room freestanding L7 DPI parsers (TLS ClientHello SNI, HTTP Host,
 * BitTorrent/DHT/uTP/STUN), dot-boundary longest-suffix rule table, and
 * 64-bucket LRU-evicting rolling audit aggregator.
 */
#include "algo_dpi.h"

#define DPI_RSP_F_BT_P2P    (1u << 0)
#define DPI_RSP_F_RULE_HIT  (1u << 1)
#define DPI_RSP_F_HOST_EXT  (1u << 2)

static void dpi_zero(void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n--)
        *d++ = 0u;
}

static void dpi_copy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n--)
        *d++ = *s++;
}

static int dpi_eq_bytes(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        if (a[i] != b[i])
            return 0;
    }
    return 1;
}

static uint16_t dpi_get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t dpi_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint8_t dpi_tolower(uint8_t c)
{
    if (c >= (uint8_t)'A' && c <= (uint8_t)'Z')
        return (uint8_t)(c + ((uint8_t)'a' - (uint8_t)'A'));
    return c;
}

static int dpi_is_host_char(uint8_t c)
{
    if (c >= (uint8_t)'a' && c <= (uint8_t)'z')
        return 1;
    if (c >= (uint8_t)'A' && c <= (uint8_t)'Z')
        return 1;
    if (c >= (uint8_t)'0' && c <= (uint8_t)'9')
        return 1;
    if (c == (uint8_t)'-' || c == (uint8_t)'.' || c == (uint8_t)'_')
        return 1;
    return 0;
}

static int dpi_find_subseq(const uint8_t *hay, uint32_t hlen,
                           const char *needle, uint32_t nlen)
{
    uint32_t i;

    if (nlen == 0u || hlen < nlen)
        return 0;
    for (i = 0u; i <= hlen - nlen; i++) {
        if (dpi_eq_bytes(hay + i, (const uint8_t *)needle, nlen))
            return 1;
    }
    return 0;
}

static int dpi_copy_host_lower(const uint8_t *src, uint32_t n,
                               char *out, uint8_t *out_len)
{
    uint32_t i;

    if (n == 0u || n >= AIROHA_NPU_DPI_HOST_LEN)
        return 0;
    for (i = 0u; i < n; i++) {
        if (!dpi_is_host_char(src[i]))
            return 0;
    }
    for (i = 0u; i < n; i++)
        out[i] = (char)dpi_tolower(src[i]);
    out[n] = '\0';
    *out_len = (uint8_t)n;
    return 1;
}

void npu_dpi_init(struct npu_dpi_ctx *ctx, uint32_t hart_id)
{
    if (!ctx)
        return;
    dpi_zero(ctx, sizeof(*ctx));
    ctx->stats.max_rules = AIROHA_NPU_DPI_MAX_RULES;
    ctx->stats.hart_id = hart_id;
}

void npu_dpi_reset_stats(struct npu_dpi_ctx *ctx)
{
    uint32_t active_rules;
    uint32_t hart_id;

    if (!ctx)
        return;
    active_rules = ctx->stats.active_rules;
    hart_id = ctx->stats.hart_id;
    dpi_zero(ctx->buckets, sizeof(ctx->buckets));
    dpi_zero(&ctx->stats, sizeof(ctx->stats));
    ctx->stats.active_rules = active_rules;
    ctx->stats.max_rules = AIROHA_NPU_DPI_MAX_RULES;
    ctx->stats.audit_buckets_active = 0u;
    ctx->stats.hart_id = hart_id;
}

void npu_dpi_clear_rules(struct npu_dpi_ctx *ctx)
{
    if (!ctx)
        return;
    dpi_zero(ctx->rules, sizeof(ctx->rules));
    ctx->stats.active_rules = 0u;
}

int npu_dpi_add_rule(struct npu_dpi_ctx *ctx,
                     const struct airoha_npu_dpi_rule_req *req)
{
    char norm[AIROHA_NPU_DPI_RULE_LEN];
    uint32_t i;
    uint32_t free_idx = AIROHA_NPU_DPI_MAX_RULES;
    uint8_t exact_flag;

    if (!ctx || !req)
        return -1;
    if (req->pattern_len == 0u || req->pattern_len > AIROHA_NPU_DPI_RULE_LEN)
        return -1;
    for (i = 0u; i < req->pattern_len; i++) {
        uint8_t c = (uint8_t)req->pattern[i];

        if (!dpi_is_host_char(c))
            return -1;
        norm[i] = (char)dpi_tolower(c);
    }
    exact_flag = (uint8_t)(req->flags & AIROHA_NPU_DPI_RULE_F_EXACT);
    for (i = 0u; i < AIROHA_NPU_DPI_MAX_RULES; i++) {
        struct npu_dpi_rule *r = &ctx->rules[i];

        if (!r->valid) {
            if (free_idx == AIROHA_NPU_DPI_MAX_RULES)
                free_idx = i;
            continue;
        }
        if (r->len == req->pattern_len &&
            (uint8_t)(r->flags & AIROHA_NPU_DPI_RULE_F_EXACT) == exact_flag &&
            dpi_eq_bytes((const uint8_t *)r->pattern,
                         (const uint8_t *)norm, req->pattern_len)) {
            r->grp_id = req->grp_id;
            r->cos = req->cos;
            r->flags = req->flags;
            return 0;
        }
    }
    if (free_idx >= AIROHA_NPU_DPI_MAX_RULES)
        return -2;
    {
        struct npu_dpi_rule *r = &ctx->rules[free_idx];

        dpi_zero(r, sizeof(*r));
        r->valid = 1u;
        r->grp_id = req->grp_id;
        r->cos = req->cos;
        r->flags = req->flags;
        r->len = req->pattern_len;
        dpi_copy(r->pattern, norm, req->pattern_len);
        ctx->stats.active_rules++;
    }
    return 0;
}

const struct npu_dpi_rule *npu_dpi_match_rule(const struct npu_dpi_ctx *ctx,
                                              const char *host,
                                              uint8_t host_len)
{
    const struct npu_dpi_rule *best = (const struct npu_dpi_rule *)0;
    uint32_t i;

    if (!ctx || !host || host_len == 0u)
        return best;
    for (i = 0u; i < AIROHA_NPU_DPI_MAX_RULES; i++) {
        const struct npu_dpi_rule *r = &ctx->rules[i];
        int exact;
        uint32_t off;

        if (!r->valid || r->len == 0u || r->len > host_len)
            continue;
        exact = (r->flags & AIROHA_NPU_DPI_RULE_F_EXACT) != 0u;
        if (exact) {
            if (r->len != host_len)
                continue;
            if (!dpi_eq_bytes((const uint8_t *)host,
                              (const uint8_t *)r->pattern, r->len))
                continue;
        } else {
            off = (uint32_t)host_len - (uint32_t)r->len;
            if (off > 0u && host[off - 1u] != '.' && r->pattern[0] != '.')
                continue;
            if (!dpi_eq_bytes((const uint8_t *)(host + off),
                              (const uint8_t *)r->pattern, r->len))
                continue;
        }
        if (!best || r->len > best->len ||
            (r->len == best->len && exact &&
             (best->flags & AIROHA_NPU_DPI_RULE_F_EXACT) == 0u)) {
            best = r;
        }
    }
    return best;
}

int npu_dpi_parse_tls_sni(const uint8_t *payload, uint16_t len,
                          char *host_out, uint8_t *host_len_out)
{
    uint32_t pos;
    uint32_t end;
    uint32_t rec_len;
    uint32_t hs_len;
    uint32_t skip;
    uint32_t ext_len;
    uint32_t ext_end;

    if (!payload || !host_out || !host_len_out)
        return 0;
    *host_len_out = 0u;
    if (len < 9u)
        return 0;
    /* TLS Handshake record (0x16), SSL 3.0 / TLS 1.0..1.3 (0x03 0x00..0x04) */
    if (payload[0] != 0x16u || payload[1] != 0x03u || payload[2] > 0x04u)
        return 0;
    rec_len = dpi_get_be16(payload + 3u);
    end = len;
    if (rec_len < end - 5u)
        end = 5u + rec_len;
    pos = 5u;
    if (end - pos < 4u || payload[pos] != 0x01u)
        return 0;
    hs_len = ((uint32_t)payload[pos + 1u] << 16) |
             ((uint32_t)payload[pos + 2u] << 8) |
             (uint32_t)payload[pos + 3u];
    pos += 4u;
    if (hs_len < end - pos)
        end = pos + hs_len;

    /* ClientHello: legacy_version(2) + random(32) */
    if (end - pos < 34u)
        return 0;
    pos += 34u;

    /* session_id */
    if (end - pos < 1u)
        return 0;
    skip = payload[pos++];
    if (end - pos < skip)
        return 0;
    pos += skip;

    /* cipher_suites */
    if (end - pos < 2u)
        return 0;
    skip = dpi_get_be16(payload + pos);
    pos += 2u;
    if (end - pos < skip)
        return 0;
    pos += skip;

    /* compression_methods */
    if (end - pos < 1u)
        return 0;
    skip = payload[pos++];
    if (end - pos < skip)
        return 0;
    pos += skip;

    /* extensions */
    if (end - pos < 2u)
        return 0;
    ext_len = dpi_get_be16(payload + pos);
    pos += 2u;
    ext_end = (ext_len < end - pos) ? (pos + ext_len) : end;

    while (ext_end - pos >= 4u) {
        uint16_t ext_type = dpi_get_be16(payload + pos);
        uint16_t el = dpi_get_be16(payload + pos + 2u);

        pos += 4u;
        if (ext_end - pos < el)
            break;
        if (ext_type == 0x0000u) {
            uint16_t list_len;
            uint32_t p2;
            uint32_t sni_end;

            if (el < 2u)
                return 0;
            list_len = dpi_get_be16(payload + pos);
            p2 = pos + 2u;
            sni_end = (list_len < (uint32_t)el - 2u) ? (p2 + list_len) : (pos + el);
            while (sni_end - p2 >= 3u) {
                uint8_t name_type = payload[p2];
                uint16_t name_len = dpi_get_be16(payload + p2 + 1u);

                p2 += 3u;
                if (sni_end - p2 < name_len)
                    return 0;
                if (name_type == 0x00u)
                    return dpi_copy_host_lower(payload + p2, name_len,
                                               host_out, host_len_out);
                p2 += name_len;
            }
            return 0;
        }
        pos += el;
    }
    return 0;
}

static int dpi_match_http_method(const uint8_t *p, uint16_t len)
{
    static const struct {
        const char *name;
        uint8_t len;
    } methods[8] = {
        { "GET ",     4u },
        { "POST ",    5u },
        { "HEAD ",    5u },
        { "PUT ",     4u },
        { "DELETE ",  7u },
        { "CONNECT ", 8u },
        { "OPTIONS ", 8u },
        { "PATCH ",   6u },
    };
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        if (len >= methods[i].len &&
            dpi_eq_bytes(p, (const uint8_t *)methods[i].name, methods[i].len))
            return 1;
    }
    return 0;
}

int npu_dpi_parse_http_host(const uint8_t *payload, uint16_t len,
                            char *host_out, uint8_t *host_len_out)
{
    uint32_t pos = 0u;

    if (!payload || !host_out || !host_len_out)
        return 0;
    *host_len_out = 0u;
    if (!dpi_match_http_method(payload, len))
        return 0;

    /* Advance to the first header line after the request line. */
    while (pos < len && payload[pos] != (uint8_t)'\n')
        pos++;
    if (pos >= len)
        return 0;
    pos++;

    while (pos < len) {
        if (payload[pos] == (uint8_t)'\n' ||
            (payload[pos] == (uint8_t)'\r' && pos + 1u < len &&
             payload[pos + 1u] == (uint8_t)'\n'))
            return 0;

        if ((uint32_t)len - pos >= 5u &&
            dpi_tolower(payload[pos + 0u]) == (uint8_t)'h' &&
            dpi_tolower(payload[pos + 1u]) == (uint8_t)'o' &&
            dpi_tolower(payload[pos + 2u]) == (uint8_t)'s' &&
            dpi_tolower(payload[pos + 3u]) == (uint8_t)'t' &&
            payload[pos + 4u] == (uint8_t)':') {
            uint32_t hstart;
            uint32_t hend;

            pos += 5u;
            while (pos < len &&
                   (payload[pos] == (uint8_t)' ' ||
                    payload[pos] == (uint8_t)'\t'))
                pos++;
            hstart = pos;
            hend = pos;
            while (hend < len) {
                uint8_t c = payload[hend];

                if (c == (uint8_t)'\r' || c == (uint8_t)'\n' ||
                    c == (uint8_t)' ' || c == (uint8_t)'\t' ||
                    c == (uint8_t)':')
                    break;
                hend++;
            }
            return dpi_copy_host_lower(payload + hstart, hend - hstart,
                                       host_out, host_len_out);
        }

        while (pos < len && payload[pos] != (uint8_t)'\n')
            pos++;
        if (pos >= len)
            return 0;
        pos++;
    }
    return 0;
}

uint8_t npu_dpi_detect_p2p_stun(uint8_t ip_proto, const uint8_t *payload,
                                uint16_t len)
{
    if (!payload || len == 0u)
        return AIROHA_NPU_DPI_L7_UNKNOWN;

    if (ip_proto == 6u) {
        if (len >= 20u && payload[0] == 0x13u &&
            dpi_eq_bytes(payload + 1u,
                         (const uint8_t *)"BitTorrent protocol", 19u))
            return AIROHA_NPU_DPI_L7_BT_PEER;
        return AIROHA_NPU_DPI_L7_UNKNOWN;
    }

    if (ip_proto == 17u) {
        /* RFC 5389/8489 STUN magic cookie */
        if (len >= 20u && (payload[0] & 0xC0u) == 0u &&
            payload[4] == 0x21u && payload[5] == 0x12u &&
            payload[6] == 0xA4u && payload[7] == 0x42u)
            return AIROHA_NPU_DPI_L7_STUN;

        /* BEP 5 bencoded BitTorrent DHT (KRPC) */
        if ((len >= 12u &&
             dpi_eq_bytes(payload, (const uint8_t *)"d1:ad2:id20:", 12u)) ||
            (len >= 12u &&
             dpi_eq_bytes(payload, (const uint8_t *)"d1:rd2:id20:", 12u)) ||
            (len >= 16u &&
             dpi_eq_bytes(payload, (const uint8_t *)"d1:", 3u) &&
             (dpi_find_subseq(payload, len, "1:q", 3u) ||
              dpi_find_subseq(payload, len, "1:r", 3u)) &&
             (dpi_find_subseq(payload, len, "find_node", 9u) ||
              dpi_find_subseq(payload, len, "get_peers", 9u) ||
              dpi_find_subseq(payload, len, "announce_peer", 13u) ||
              dpi_find_subseq(payload, len, "ping", 4u))))
            return AIROHA_NPU_DPI_L7_BT_DHT;

        /* BEP 29 uTP header */
        if (len >= 20u && (payload[0] & 0x0Fu) == 1u &&
            (payload[0] >> 4) <= 4u && payload[1] <= 2u) {
            uint32_t wnd = dpi_get_be32(payload + 12u);
            uint16_t seq = dpi_get_be16(payload + 16u);
            uint16_t ack = dpi_get_be16(payload + 18u);

            if (wnd != 0u || seq != 0u || ack != 0u)
                return AIROHA_NPU_DPI_L7_BT_UTP;
        }
    }

    return AIROHA_NPU_DPI_L7_UNKNOWN;
}

void npu_dpi_audit_ingest(struct npu_dpi_ctx *ctx,
                          const struct airoha_npu_dpi_audit_event *ev)
{
    uint32_t i;
    uint32_t free_idx = AIROHA_NPU_DPI_MAX_BUCKETS;
    uint32_t lru_idx = 0u;
    uint32_t lru_ts = 0xFFFFFFFFu;
    struct npu_dpi_bucket *b;

    if (!ctx || !ev)
        return;
    ctx->stats.audit_events_in++;

    for (i = 0u; i < AIROHA_NPU_DPI_MAX_BUCKETS; i++) {
        b = &ctx->buckets[i];
        if (!b->active) {
            if (free_idx == AIROHA_NPU_DPI_MAX_BUCKETS)
                free_idx = i;
            continue;
        }
        if (b->grp_id == ev->grp_id && dpi_eq_bytes(b->mac, ev->mac, 6u)) {
            b->rx_bytes += ev->rx_bytes;
            b->tx_bytes += ev->tx_bytes;
            b->hits += ev->hits;
            if (ev->ts_sec > b->last_ts)
                b->last_ts = ev->ts_sec;
            if (ev->l7_proto != AIROHA_NPU_DPI_L7_UNKNOWN)
                b->l7_proto = ev->l7_proto;
            return;
        }
        if (b->last_ts < lru_ts) {
            lru_ts = b->last_ts;
            lru_idx = i;
        }
    }

    if (free_idx < AIROHA_NPU_DPI_MAX_BUCKETS) {
        b = &ctx->buckets[free_idx];
        ctx->stats.audit_buckets_active++;
    } else {
        b = &ctx->buckets[lru_idx];
        ctx->stats.audit_bucket_evictions++;
    }
    dpi_zero(b, sizeof(*b));
    b->active = 1u;
    dpi_copy(b->mac, ev->mac, 6u);
    b->grp_id = ev->grp_id;
    b->l7_proto = ev->l7_proto;
    b->hits = ev->hits;
    b->last_ts = ev->ts_sec;
    b->rx_bytes = ev->rx_bytes;
    b->tx_bytes = ev->tx_bytes;
}

void npu_dpi_audit_drain(struct npu_dpi_ctx *ctx, uint32_t start_idx,
                         struct airoha_npu_dpi_audit_drain_rsp *rsp)
{
    uint32_t i;

    if (!ctx || !rsp)
        return;
    dpi_zero(rsp, sizeof(*rsp));
    rsp->total_active = ctx->stats.audit_buckets_active;
    i = start_idx;
    while (i < AIROHA_NPU_DPI_MAX_BUCKETS &&
           rsp->returned < AIROHA_NPU_DPI_AUDIT_DRAIN_MAX) {
        const struct npu_dpi_bucket *b = &ctx->buckets[i];

        if (b->active) {
            struct airoha_npu_dpi_audit_bucket *out =
                &rsp->buckets[rsp->returned++];

            dpi_copy(out->mac, b->mac, 6u);
            out->grp_id = b->grp_id;
            out->l7_proto = b->l7_proto;
            out->hits = b->hits;
            out->last_ts = b->last_ts;
            out->rx_bytes = b->rx_bytes;
            out->tx_bytes = b->tx_bytes;
        }
        i++;
    }
    while (i < AIROHA_NPU_DPI_MAX_BUCKETS && !ctx->buckets[i].active)
        i++;
    rsp->next_idx = i;
    ctx->stats.audit_drains++;
}

void npu_dpi_classify_pkt(struct npu_dpi_ctx *ctx,
                          const struct airoha_npu_dpi_pkt_req *req,
                          uint32_t now_sec,
                          struct airoha_npu_dpi_pkt_rsp *rsp)
{
    uint16_t plen;

    if (!ctx || !req || !rsp)
        return;
    dpi_zero(rsp, sizeof(*rsp));
    plen = req->payload_len;
    if (plen > AIROHA_NPU_DPI_PKT_SAMPLE_MAX) {
        ctx->stats.parse_errors++;
        return;
    }
    ctx->stats.pkts_classified++;

    if (req->ip_proto == 6u) {
        if (npu_dpi_parse_tls_sni(req->payload, plen,
                                  rsp->host, &rsp->host_len)) {
            rsp->l7_proto = AIROHA_NPU_DPI_L7_TLS_SNI;
            rsp->flags |= DPI_RSP_F_HOST_EXT;
            ctx->stats.tls_sni_hits++;
        } else if (npu_dpi_parse_http_host(req->payload, plen,
                                           rsp->host, &rsp->host_len)) {
            rsp->l7_proto = AIROHA_NPU_DPI_L7_HTTP_HOST;
            rsp->flags |= DPI_RSP_F_HOST_EXT;
            ctx->stats.http_host_hits++;
        } else {
            uint8_t p2p = npu_dpi_detect_p2p_stun(6u, req->payload, plen);

            if (p2p == AIROHA_NPU_DPI_L7_BT_PEER) {
                rsp->l7_proto = p2p;
                rsp->matched = 1u;
                rsp->flags |= DPI_RSP_F_BT_P2P;
                ctx->stats.p2p_bt_hits++;
            }
        }
    } else if (req->ip_proto == 17u) {
        uint8_t p2p = npu_dpi_detect_p2p_stun(17u, req->payload, plen);

        if (p2p == AIROHA_NPU_DPI_L7_BT_DHT ||
            p2p == AIROHA_NPU_DPI_L7_BT_UTP) {
            rsp->l7_proto = p2p;
            rsp->matched = 1u;
            rsp->flags |= DPI_RSP_F_BT_P2P;
            ctx->stats.p2p_bt_hits++;
        } else if (p2p == AIROHA_NPU_DPI_L7_STUN) {
            rsp->l7_proto = p2p;
            rsp->matched = 1u;
            ctx->stats.stun_hits++;
        }
    }

    if ((rsp->flags & DPI_RSP_F_HOST_EXT) != 0u) {
        const struct npu_dpi_rule *r =
            npu_dpi_match_rule(ctx, rsp->host, rsp->host_len);

        if (r) {
            rsp->matched = 1u;
            rsp->grp_id = r->grp_id;
            rsp->cos = r->cos;
            rsp->flags |= DPI_RSP_F_RULE_HIT;
            if ((r->flags & AIROHA_NPU_DPI_RULE_F_BT) != 0u)
                rsp->flags |= DPI_RSP_F_BT_P2P;
            ctx->stats.rule_matches++;
        }
    }

    if ((req->flags & AIROHA_NPU_DPI_PKT_F_AUDIT) != 0u && rsp->matched) {
        struct airoha_npu_dpi_audit_event ev;

        dpi_zero(&ev, sizeof(ev));
        dpi_copy(ev.mac, req->src_mac, 6u);
        ev.grp_id = rsp->grp_id;
        ev.l7_proto = rsp->l7_proto;
        ev.tx_bytes = req->pkt_bytes ? req->pkt_bytes : plen;
        ev.hits = 1u;
        ev.ts_sec = now_sec;
        npu_dpi_audit_ingest(ctx, &ev);
    }
}
