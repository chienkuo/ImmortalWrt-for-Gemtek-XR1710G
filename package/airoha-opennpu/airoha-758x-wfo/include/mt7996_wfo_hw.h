/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room EN7581 + MT7996 (BE19000 / Eagle HW-RRO v3.0) Wi-Fi Offload
 * hardware descriptor formats, SRAM layout, mainline mt76 Mailbox ABI,
 * and portable MMIO/DMA abstraction (bare-metal RV32 + host simulation).
 */
#ifndef MT7996_WFO_HW_H
#define MT7996_WFO_HW_H

#include <stdint.h>
#include <stddef.h>
#ifdef WFO_MT7996_HOST_TEST
#include <string.h>
#endif
#include "airoha_soc_map.h"

/* -------------------------------------------------------------------------
 * 1. Capacity & Ring Depth Constants (MT7996 BE19000 / Dual-HIF)
 * ------------------------------------------------------------------------- */
#define MT7996_WFO_RX_BUF_COUNT         16384u  /* 16K x 2 KiB = 32 MiB in DTS pkt */
#define MT7996_WFO_TX_BUF_MAX           28672u  /* Up to 28K x 2 KiB = 56 MiB in DTS tx-pkt */
#define MT7996_WFO_TX_TOKEN_MIN         2048u
#define MT7996_WFO_TX_TOKEN_DEFAULT     16384u  /* Matches naoki66 999d for fw 0.1111 */
#define MT7996_WFO_MSDU_PG_COUNT        8192u   /* 8K x 128 B active in DTS ba */
#define MT7996_WFO_PKT_STRIDE_SHIFT     11u     /* 2048 B per pkt / tx-pkt buffer */
#define MT7996_WFO_RX_HEADROOM          128u    /* RXD/meta headroom before frame */
#define MT7996_WFO_MSDU_PG_SHIFT        7u      /* 128 B per MSDU page */

#define MT7996_WFO_TDMA_TX0_DEPTH       2048u
#define MT7996_WFO_TDMA_TX1_DEPTH       128u
#define MT7996_WFO_TDMA_RX_DEPTH        1024u

#define MT7996_WFO_RRO_BAND0_DEPTH      1536u
#define MT7996_WFO_RRO_BAND2_DEPTH      1024u
#define MT7996_WFO_IND_CMD_DEPTH        1536u
#define MT7996_WFO_MSDU_PG_B0_DEPTH     256u
#define MT7996_WFO_MSDU_PG_B1_DEPTH     512u
#define MT7996_WFO_MSDU_PG_B2_DEPTH     1024u
#define MT7996_WFO_TX_BAND0_DEPTH       512u
#define MT7996_WFO_TX_BAND2_DEPTH       1024u
#define MT7996_WFO_TXFREE_DEF_DEPTH     512u

#define MT7996_WFO_PART12_DEPTH         2048u
#define MT7996_WFO_SLOW_RX_DEPTH        512u
#define MT7996_WFO_EXTRA_RX_DEPTH       128u
#define MT7996_WFO_SLOW_TX_DEPTH        512u
#define MT7996_WFO_HOSTADPT_RX_DEPTH    512u
#define MT7996_WFO_HOSTADPT_TX_COPY_MAX 1792u
#define MT7996_WFO_TXWI_COPY_LEN        76u

#define MT7996_WFO_ADDR_ELEM_NUM        128u    /* 128 x 1 MiB tables (8 sessions each) */
#define MT7996_WFO_SESSION_NUM          1024u   /* se_id == 1024 -> common session */

/* Hardware mutex slot assignments (0..31) */
#define MT7996_MUTEX_TX_POOL_ALLOC      19u
#define MT7996_MUTEX_TX_POOL_FREE       20u
#define MT7996_MUTEX_RX_POOL_ALLOC      28u
#define MT7996_MUTEX_RX_POOL_FREE       29u

/* GDMA channel assignments (0..15) */
#define MT7996_GDMA_CH_TX_SLOW          0u      /* Hart 2: 76B txwi copy */
#define MT7996_GDMA_CH_RX_HOSTADPT      3u      /* Hart 3: RX payload -> Linux page_pool */

/* Compatibility version reported by GET_WAIT_NPU_VERSION (0.1111 -> 16K HW tokens,
 * 0.1112 -> r23 WFO main region in PCIe-visible DRAM via MIB16,
 * 0.1113 -> r24 boot telemetry + DRAM window self-test,
 * 0.1114 -> r27 INODE dialect alias (mt76 carries START_STAGE1/2 in the
 *           mailbox ifindex)
 * 0.1115 -> r28 pcie_addr telemetry dbg4/dbg5 (chip BAR reachability) */
#define MT7996_WFO_COMPAT_VERSION       1119u

/* -------------------------------------------------------------------------
 * 2. L2C-SRAM (0x3e880000..0x3e8bffff, 256 KiB) Fixed Map
 * ------------------------------------------------------------------------- */
#define WFO_L2C_OFF_TDMA_TX0            0x00000u /* 2048 * 32B = 64 KiB */
#define WFO_L2C_OFF_TDMA_TX1            0x10000u /*  128 * 32B =  4 KiB */
#define WFO_L2C_OFF_TDMA_RX0            0x11000u /* 1024 * 32B = 32 KiB */
#define WFO_L2C_OFF_TDMA_RX1            0x19000u /* 1024 * 32B = 32 KiB */
#define WFO_L2C_OFF_SLOW_TX_B0          0x21000u /*  512 * 16B =  8 KiB */
#define WFO_L2C_OFF_SLOW_TX_B2          0x23000u /*  512 * 16B =  8 KiB */
#define WFO_L2C_OFF_SLOW_RX_B0          0x25000u /*  512 * 12B =  6 KiB */
#define WFO_L2C_OFF_SLOW_RX_B2          0x26800u /*  512 * 12B =  6 KiB */
#define WFO_L2C_OFF_EXTRA_RX_0          0x28000u /*  128 * 12B = 1.5 KiB */
#define WFO_L2C_OFF_EXTRA_RX_1          0x28600u /*  128 * 12B = 1.5 KiB */
#define WFO_L2C_OFF_MSDU_PG_RING        0x28C00u /* 8192 *  2B = 16 KiB */
#define WFO_L2C_OFF_RX_BUFID_RING       0x2CC00u /* 16384*  2B = 32 KiB */
#define WFO_L2C_OFF_PART12_RING         0x34C00u /* 2048 * 16B = 32 KiB */
#define WFO_L2C_OFF_END                 0x3CC00u /* < 0x40000 (256 KiB) */

/* -------------------------------------------------------------------------
 * 3. Main SRAM (0x3e81e000..0x3e877fff) PCIe-Visible WFDMA & TXD Layout
 *    Total = 416 KiB (0x68000).  Budget: main SRAM ends 0x3e878000, so the
 *    static .npu_sram_work segment plus this layout must stay <= 480 KiB.
 *    mt7996_wfo_boot_init() refuses pool init when it does not fit - keep
 *    large non-DMA structures (e.g. TCN state) in DRAM .bss instead.
 * ------------------------------------------------------------------------- */
#define WFO_MAIN_OFF_RRO_BAND0          0x00000u /* 1536 * 16B = 24 KiB */
#define WFO_MAIN_OFF_RRO_BAND2          0x06000u /* 1024 * 16B = 16 KiB */
#define WFO_MAIN_OFF_TX_BAND0           0x0A000u /*  512 * 16B =  8 KiB */
#define WFO_MAIN_OFF_TX_BAND2           0x0C000u /* 1024 * 16B = 16 KiB */
#define WFO_MAIN_OFF_IND_CMD            0x10000u /* 1536 *  8B = 12 KiB */
#define WFO_MAIN_OFF_MSDU_PG_B0         0x13000u /*  256 * 16B =  4 KiB */
#define WFO_MAIN_OFF_MSDU_PG_B1         0x14000u /*  512 * 16B =  8 KiB */
#define WFO_MAIN_OFF_MSDU_PG_B2         0x16000u /* 1024 * 16B = 16 KiB */
#define WFO_MAIN_OFF_TXD_FAST_B0        0x1A000u /*  512 * 128B= 64 KiB */
#define WFO_MAIN_OFF_TXD_FAST_B2        0x2A000u /* 1024 * 128B=128 KiB */
#define WFO_MAIN_OFF_TX_BUFID_RING      0x4A000u /* 28672*  2B = 56 KiB */
#define WFO_MAIN_OFF_TXD_SLOW_B0        0x58000u /*  256 * 128B= 32 KiB */
#define WFO_MAIN_OFF_TXD_SLOW_B2        0x60000u /*  256 * 128B= 32 KiB */
#define WFO_MAIN_TOTAL_BYTES            0x68000u /* 416 KiB */

/* -------------------------------------------------------------------------
 * 4. Hardware Descriptor Structs (All Verified Bit-Exact)
 * ------------------------------------------------------------------------- */

/* FE TDMA 32-Byte TX/RX Descriptor (0x1fb50800 / 0x1fb50900) */
struct fe_tdma_desc {
    uint32_t w0;
    uint32_t w1;        /* bit31=DDONE; [15:0]=len (TX min 60B, RX 2048B) */
    uint32_t pkt_paddr; /* w2: pkt_paddr | 0x80000000 */
    uint32_t w3;
    uint32_t info0;     /* w4: TX: 0x80000000|(buf_id<<14)
                         *     RX: wcid=[24:14], band=[25], tid=[29:26] */
    uint32_t info1;     /* w5: TX: 0x7f4087ff (CDM4/PSE -> PPE1/2) */
    uint32_t info2;     /* w6: RX: bss_idx=[30:24], am_flag=[31] */
    uint32_t w7;
};
_Static_assert(sizeof(struct fe_tdma_desc) == 32u, "fe_tdma_desc is 32B");

#define FE_TDMA_TX_INFO1_PPE            0x7F4087FFu
#define FE_TDMA_DDONE_BIT               0x80000000u
#define FE_TDMA_RX_BUF_LEN              0x00000800u

/* MT7996 PCIe WFDMA 16-Byte Descriptor (TXDMAD / RXDMAD) */
struct mt7996_wfdma_desc {
    uint32_t buf0;      /* w0: physical address (SRAM 0x1e8xxxxx or DRAM 0x8xxxxxxx) */
    uint32_t ctrl;      /* w1: bit31=DDONE, [29:16]=SDL0, bit30=LS0, [15:0]=flags/SDL1 */
    uint32_t buf1;      /* w2: RXDMAD token_id<<16; TXDMAD slow-path skb_paddr */
    uint32_t info;      /* w3: RXDMAD magic_cnt<<28 */
};
_Static_assert(sizeof(struct mt7996_wfdma_desc) == 16u, "wfdma_desc is 16B");

#define MT7996_RXDMAD_CTRL_RRO          0x07000100u /* SDL0=1792B + bit8 */
#define MT7996_RXDMAD_CTRL_MSDU_PG      0x00800100u /* SDL0=128B  + bit8 */
#define MT7996_TXDMAD_CTRL_DDONE        0x80000000u
#define MT7996_TXDMAD_CTRL_FAST         0x40800000u /* LS0=1, SDL0=128B, DDONE=0 */
#define MT7996_TXDMAD_CTRL_SLOW_BASE    0x004C4000u /* SDL0=76B (0x4c), LS1=1 (bit14) */

/* MT7996 Fast-Path 128-Byte HW TXD + TXP */
struct mt7996_hw_txd_fast {
    uint32_t w[32];
};
_Static_assert(sizeof(struct mt7996_hw_txd_fast) == 128u, "hw_txd_fast is 128B");

/* MT7996 HW-RRO v3.0 8-Byte Indication Command */
struct mt7996_ind_cmd {
    uint32_t w0; /* [11:0]=se_id, [27:16]=start_sn, [31:28]=ind_reason */
    uint32_t w1; /* [12:0]=ind_cnt, [31:29]=magic_cnt (init 7 = 0xe0000000) */
};
_Static_assert(sizeof(struct mt7996_ind_cmd) == 8u, "ind_cmd is 8B");

/* MT7996 HW-RRO v3.0 8-Byte Address Element (in addr_elem[0..127] / session) */
struct mt7996_rro_addr_elem {
    uint32_t w0; /* msdu_pg low physical address */
    uint32_t w1; /* [31:24]=signature (sn>>10; 0xff=invalid), low bits=flags/hi */
};
_Static_assert(sizeof(struct mt7996_rro_addr_elem) == 8u, "rro_addr_elem is 8B");

/* MT7996 HW-RRO v3.0 24-Byte MSDU Entry inside 128B msdu_pg */
struct mt7996_msdu_entry {
    uint32_t w0; /* buf_paddr_lo */
    uint32_t w1; /* [30]=!ls0, [29:16]=sdl0, [15:14]=hdr_off_en(1), [10:4]=hdr_off */
    uint32_t w2;
    uint32_t w3;
    uint32_t w4; /* [15:0]=buf_id */
    uint32_t w5;
};
_Static_assert(sizeof(struct mt7996_msdu_entry) == 24u, "msdu_entry is 24B");

struct mt7996_msdu_pg {
    struct mt7996_msdu_entry msdu[5]; /* 5 * 24B = 120B */
    uint32_t next_pg_paddr;           /* +120 */
    uint32_t ctrl;                    /* +124: bit31 = last/done, [2:0]=cnt */
};
_Static_assert(sizeof(struct mt7996_msdu_pg) == 128u, "msdu_pg is 128B");

/* HostADPT (0x1ec0d000) 208-Byte TX Descriptor (TX2=+0xa0, TX3=+0xb0) */
struct wfo_hostadpt_tx_desc {
    uint32_t ctrl;       /* bit0=DONE(host->NPU), [17:1]=vend_len, [30:18]=len */
    uint32_t pkt_paddr;  /* linearized skb DMA physical address */
    uint32_t rsv[2];
    uint8_t  txwi[192];  /* MT7996 HW TXWI (first 76B copied to npu_txd_addr) */
};
_Static_assert(sizeof(struct wfo_hostadpt_tx_desc) == 208u, "hostadpt_tx_desc is 208B");

/* HostADPT (0x1ec0d000) 24-Byte RX Descriptor (RX0=+0x180, RX1=+0x190) */
struct wfo_hostadpt_rx_desc {
    uint32_t ctrl;       /* bit0=DONE(NPU->host), [14:1]=cur_len, [28:15]=pkt_len, bit29=ppe_valid */
    uint32_t info;       /* [15:0]=foe_entry, [20:16]=crsn, [31:26]=src_port/flags */
    uint32_t hdr_w0;     /* original RXD word0 */
    uint32_t pkt_paddr;  /* host page_pool DMA physical address */
    uint32_t rsv[2];
};
_Static_assert(sizeof(struct wfo_hostadpt_rx_desc) == 24u, "hostadpt_rx_desc is 24B");

/* HostADPT register offsets from AIROHA_NPU_HOSTADPT_BASE (0x1ec0d000) */
#define WFO_HADPT_TX2_BASE              0x00A0u
#define WFO_HADPT_TX2_CNT               0x00A4u
#define WFO_HADPT_TX2_CPU               0x00A8u
#define WFO_HADPT_TX2_DMA               0x00ACu
#define WFO_HADPT_TX3_BASE              0x00B0u
#define WFO_HADPT_TX3_CNT               0x00B4u
#define WFO_HADPT_TX3_CPU               0x00B8u
#define WFO_HADPT_TX3_DMA               0x00BCu
#define WFO_HADPT_RX0_BASE              0x0180u
#define WFO_HADPT_RX0_CNT               0x0184u
#define WFO_HADPT_RX0_DMA               0x0188u /* NPU writes to kick ARM64 IRQ */
#define WFO_HADPT_RX0_CPU               0x018Cu
#define WFO_HADPT_RX1_BASE              0x0190u
#define WFO_HADPT_RX1_CNT               0x0194u
#define WFO_HADPT_RX1_DMA               0x0198u
#define WFO_HADPT_RX1_CPU               0x019Cu

/* -------------------------------------------------------------------------
 * 5. Internal Cross-Hart SPSC Ring Items (in L2C-SRAM)
 * ------------------------------------------------------------------------- */

/* Hart 6 -> Hart 5 (2048 * 16B) */
struct wfo_part12_item {
    uint32_t state;      /* 4=valid, 254=consumed sentinel, 0=empty */
    uint32_t buf_id;
    uint32_t meta;       /* bit1=hdr_off_en, [16:3]=sdl0, [23:16]=hdr_off<<1, bit0=band */
    uint32_t rsv;
};
_Static_assert(sizeof(struct wfo_part12_item) == 16u, "part12_item is 16B");

#define WFO_PART12_STATE_EMPTY          0u
#define WFO_PART12_STATE_VALID          4u
#define WFO_PART12_STATE_CONSUMED       254u

/* Slow-path RX Queue -> Hart 3 HostADPT RX0/RX1 (512 * 12B) */
struct wfo_slow_rx_item {
    int32_t  buf_id;     /* >=0 valid rx buf_id, -1 invalid/empty */
    uint16_t foe_entry;  /* +4: PPE FOE index (0 if non-PPE) */
    uint16_t pkt_len;    /* +6: payload length */
    uint16_t cur_len;    /* +8: segment length (usually == pkt_len) */
    uint8_t  flags;      /* +10: bit0=valid, bit1=ppe_valid, [7:2]=src_port */
    uint8_t  crsn;       /* +11: 5-bit PPE CPU reason */
};
_Static_assert(sizeof(struct wfo_slow_rx_item) == 12u, "slow_rx_item is 12B");

/* Hart 3 -> Hart 2 Slow-Path TX SW Queue (512 * 16B) */
struct wfo_slow_tx_item {
    uint32_t txd_paddr;  /* +0: pre-allocated slot in npu_txd_addr */
    uint32_t skb_paddr;  /* +4: linearized skb DMA addr */
    uint16_t skb_len;    /* +8: skb payload bytes */
    uint16_t token_id;   /* +10: host token_id (or 0) */
    uint8_t  valid;      /* +12: 1=ready for Hart 2, 0=empty */
    uint8_t  band;       /* +13: 0=Band0/1, 1=Band2 */
    uint16_t rsv;
};
_Static_assert(sizeof(struct wfo_slow_tx_item) == 16u, "slow_tx_item is 16B");

/* -------------------------------------------------------------------------
 * 6. Mainline Linux mt76 WLAN Mailbox Wire Protocol (NPU_FUNC_WIFI = 0)
 * ------------------------------------------------------------------------- */
#define WFO_WLAN_OP_SET                 1u
#define WFO_WLAN_OP_SET_NO_WAIT         2u
#define WFO_WLAN_OP_GET                 3u
#define WFO_WLAN_OP_GET_NO_WAIT         4u

/* Active GET_WAIT func_id values used by mainline mt76 */
#define WLAN_GET_NPU_INFO               0u
#define WLAN_GET_RXDESC_BASE            4u
#define WLAN_GET_NPU_VERSION            10u

/* Active SET_WAIT func_id values used by mainline mt76 */
#define WLAN_SET_PCIE_ADDR              0u
#define WLAN_SET_DESC                   1u
#define WLAN_SET_DRAM_BA_NODE_ADDR      7u
#define WLAN_SET_PKT_BUF_ADDR           8u
#define WLAN_SET_IS_FORCE_TO_CPU        12u
#define WLAN_SET_PCIE_PORT_TYPE         14u
#define WLAN_SET_NPU_BAND0_ONCPU        18u
#define WLAN_SET_TX_RING_PCIE_ADDR      19u
#define WLAN_SET_TX_BUF_SPACE_HW_BASE   21u
#define WLAN_SET_RX_RING_TXDONE_BASE    22u
#define WLAN_SET_TX_PKT_BUF_ADDR        23u
#define WLAN_SET_INODE_TXRX_REG_ADDR    24u
#define WLAN_SET_TX_BUF_CHECK_ADDR      32u
#define WLAN_SET_TOKEN_ID_SIZE          33u

/* SET_WAIT_INODE_TXRX_REG_ADDR (func_id = 24) ifindex operations */
#define WLAN_INODE_SET_ADDR_ELEM        0u
#define WLAN_INODE_SET_SESSION          1u
#define WLAN_INODE_START_STAGE1         2u
#define WLAN_INODE_RESET_BA_SESSION     3u
#define WLAN_INODE_STOP_REQUEST         4u
#define WLAN_INODE_SET_EMI_KITE         5u /* Rejected on MT7996 (Eagle) */
#define WLAN_INODE_RESET_POOLS          6u
#define WLAN_INODE_START_STAGE2         7u

struct wfo_wlan_mbox_data {
    uint32_t hdr;     /* [3:0]=ifindex, [7:4]=func_type */
    uint32_t func_id;
    uint8_t  d[248];
};

static inline uint32_t wfo_wlan_ifindex(const struct wfo_wlan_mbox_data *m)
{
    return m->hdr & 0xFu;
}

static inline uint32_t wfo_wlan_functype(const struct wfo_wlan_mbox_data *m)
{
    return (m->hdr >> 4) & 0xFu;
}

/* -------------------------------------------------------------------------
 * 7. Central MT7996 WFO Runtime Context (shared across Harts 0..6)
 * ------------------------------------------------------------------------- */
struct mt7996_wfo_stats {
    uint32_t rro_ind_cmds;
    uint32_t rro_msdus_fast;
    uint32_t rro_msdus_slow;
    uint32_t rro_ack_sn_writes;
    uint32_t rro_refills[5];       /* RRO0, RRO2, PG0, PG1, PG2 */
    uint32_t tdma_tx_enq;
    uint32_t tdma_tx_fast_free;
    uint32_t tdma_tx_ppe_miss;
    uint32_t tdma_rx_pkts;
    uint32_t tx_fast_pkts;
    uint32_t tx_slow_pkts;
    uint32_t txfree_events;
    uint32_t txfree_tokens;
    uint32_t txfree_non_txfree;
    uint32_t hostadpt_tx_pkts;
    uint32_t hostadpt_rx_pkts;
    uint32_t pool_rx_alloc_fail;
    uint32_t pool_tx_alloc_fail;
    uint32_t pool_pg_alloc_fail;
    uint32_t mbox_cmds;
};

struct mt7996_wfo_ctx {
    /* SRAM base pointers (L2C-SRAM 256 KiB + Main SRAM 352 KiB) */
    uintptr_t l2c_base;
    uintptr_t main_base;
    /* r23: PCIe-visible PA of the "wfo-main" DRAM region holding main_base;
     * 0 = legacy placement inside main SRAM (not reachable from PCIe). */
    uint32_t  main_dram_pa;
    uint32_t  sram_ready;

    /* DTS reserved DRAM regions (< 0xc0000000) */
    uint32_t  pkt_base_pa;          /* 44 MiB RX packet pool */
    uint32_t  tx_pkt_base_pa;       /* 64 MiB TX packet pool */
    uint32_t  tx_bufid_base_pa;     /* 64 KiB (or 26 KiB) TX BufID check table */
    uint32_t  ba_base_pa;           /*  2 MiB MSDU_PG pool */
    uint32_t  token_size;           /* HW TX tokens owned by NPU (default 16384) */

    /* PCIe WFDMA register bases (physical MMIO addresses) */
    uint32_t  pcie_rro_b0_reg;
    uint32_t  pcie_rro_b2_reg;
    uint32_t  pcie_msdu_pg_reg[3];  /* Band 0, 1, 2 */
    uint32_t  pcie_ind_cmd_reg;
    uint32_t  pcie_txfree_reg;
    uint32_t  pcie_tx_b0_reg;
    uint32_t  pcie_tx_b2_reg;
    uint32_t  pcie_ack_sn_reg;

    /* Ring sizes configured via SET_WAIT_DESC */
    uint32_t  rro_b0_size;
    uint32_t  rro_b2_size;
    uint32_t  msdu_pg_size[3];
    uint32_t  ind_cmd_size;
    uint32_t  txfree_size;
    uint32_t  tx_b0_size;
    uint32_t  tx_b2_size;
    uint8_t   ring_pend_mask;     /* ring fill deferred: bit0 RRO b0, bit1 RRO b2, bit2..4 msdu_pg b0..2 */

    /* Host-allocated coherent DRAM tables (passed via Mailbox) */
    uint32_t  txfree_ring_pa;       /* MT_RXQ_TXFREE_BAND0 desc_dma */
    uint32_t  txd_dram_b0_pa;       /* Slow-path TXWI pool Band 0 */
    uint32_t  txd_dram_b2_pa;       /* Slow-path TXWI pool Band 2 */
    uint32_t  txd_dram_b0_ext_pa;
    uint32_t  txd_dram_b2_ext_pa;
    uint32_t  addr_elem_pa[MT7996_WFO_ADDR_ELEM_NUM];
    uint32_t  session_pa;

    /* HostADPT cached ring bases (0x1ec0d000) */
    uint32_t  hadpt_tx_pa[2];       /* TX2, TX3 */
    uint32_t  hadpt_tx_cnt[2];
    uint32_t  hadpt_tx_idx[2];
    uint32_t  hadpt_rx_pa[2];       /* RX0, RX1 */
    uint32_t  hadpt_rx_cnt[2];
    volatile uint8_t hadpt_reinit_tx;
    volatile uint8_t hadpt_reinit_rx;

    /* Per-ring producer/consumer cursors & magic counters */
    uint16_t  ind_cmd_idx;
    uint8_t   ind_cmd_magic;
    uint8_t   rro_b0_magic;
    uint8_t   rro_b2_magic;
    uint8_t   msdu_pg_magic[3];
    uint32_t  rro_b0_idx;
    uint32_t  rro_b2_idx;
    uint32_t  msdu_pg_idx[3];
    uint8_t   rro_b0_batch;
    uint8_t   rro_b2_batch;
    uint8_t   msdu_pg_batch[3];
    uint16_t  txfree_idx;
    uint8_t   txfree_batch;
    uint16_t  tx_b0_cpu_idx;
    uint16_t  tx_b2_cpu_idx;
    uint16_t  tdma_tx0_cpu_idx;
    uint16_t  tdma_rx_idx[2];

    /* Runtime control & safe stop handshake flags */
    uint8_t   pcie_port_type;
    uint8_t   is_force_to_cpu;
    uint8_t   tdma_initialized;
    uint8_t   rsv0;
    volatile uint8_t stop_req;
    volatile uint8_t rro_active;
    volatile uint8_t tx_fast_active;
    volatile uint8_t slow_path_active;
    volatile uint8_t txdone_active;
    volatile uint8_t hart_idle[8];

    /* BufID & SPSC queue indices */
    volatile uint16_t rx_pool_head;
    volatile uint16_t rx_pool_tail;
    volatile uint16_t tx_pool_head;
    volatile uint16_t tx_pool_tail;
    volatile uint16_t pg_pool_head;
    volatile uint16_t pg_pool_tail;
    volatile uint16_t part12_prod;
    volatile uint16_t part12_cons;
    volatile uint16_t slow_rx_prod[2];
    volatile uint16_t slow_rx_cons[2];
    volatile uint16_t slow_tx_prod[2];
    volatile uint16_t slow_tx_cons[2];

    struct mt7996_wfo_stats stats;
};

extern struct mt7996_wfo_ctx g_mt7996_wfo;

/* -------------------------------------------------------------------------
 * 8. Portable MMIO / DMA / Cache / Mutex Hooks (RV32 silicon vs Host Test)
 * ------------------------------------------------------------------------- */
#ifdef WFO_MT7996_HOST_TEST
struct mt7996_wfo_host_ops {
    uint32_t (*mmio_r32)(uint32_t addr);
    void     (*mmio_w32)(uint32_t addr, uint32_t val);
    void    *(*dram_ptr)(uint32_t paddr);
    int      (*gdma_copy)(uint32_t ch, uint32_t src_pa, uint32_t dst_pa, uint32_t len);
    uint32_t (*sram_to_pa)(const void *va);
};
void mt7996_wfo_set_host_ops(const struct mt7996_wfo_host_ops *ops);
uint32_t wfo_hw_r32(uint32_t addr);
void     wfo_hw_w32(uint32_t addr, uint32_t val);
void    *wfo_dram_uncached(uint32_t paddr);
void    *wfo_dram_cached(uint32_t paddr);
int      wfo_gdma_copy(uint32_t ch, uint32_t src_pa, uint32_t dst_pa, uint32_t len);
uint32_t wfo_sram_phys(const void *va);
static inline void wfo_dcache_inv_range(const void *va, size_t len) { (void)va; (void)len; }
static inline void wfo_fence(void) {}
static inline void wfo_mutex_lock(uint32_t id) { (void)id; }
static inline void wfo_mutex_unlock(uint32_t id) { (void)id; }
#else
#include "npu_internal.h"
#include "npu_hw_an7581.h"
#include "npu_bridge.h"

static inline uint32_t wfo_hw_r32(uint32_t addr)
{
    return *(volatile uint32_t *)(uintptr_t)addr;
}

static inline void wfo_hw_w32(uint32_t addr, uint32_t val)
{
    *(volatile uint32_t *)(uintptr_t)addr = val;
}

static inline void *wfo_dram_uncached(uint32_t paddr)
{
    return (void *)(uintptr_t)npu_phys_to_uncached(paddr);
}

static inline void *wfo_dram_cached(uint32_t paddr)
{
    return (void *)(uintptr_t)npu_phys_to_cached(paddr);
}

static inline int wfo_gdma_copy(uint32_t ch, uint32_t src_pa, uint32_t dst_pa,
                                uint32_t len)
{
    return npu_gdma_copy(ch, src_pa, dst_pa, len);
}

static inline uint32_t wfo_sram_phys(const void *va)
{
    uintptr_t v = (uintptr_t)va;

    /* r23: with the main region in DRAM its VAs live in the uncached DRAM
     * window, not the SRAM window; report the real PCIe bus address there. */
    if (g_mt7996_wfo.main_dram_pa &&
        v >= g_mt7996_wfo.main_base &&
        v < g_mt7996_wfo.main_base + (uintptr_t)WFO_MAIN_TOTAL_BYTES)
        return g_mt7996_wfo.main_dram_pa + (uint32_t)(v - g_mt7996_wfo.main_base);
    return npu_sram_to_dma_phys((uint32_t)v);
}

static inline void wfo_dcache_inv_range(const void *va, size_t len)
{
    npu_dcache_inv_range((uintptr_t)va, len);
}

static inline void wfo_fence(void)
{
    npu_fence_rw_rw();
}

static inline void wfo_mutex_lock(uint32_t id)
{
    npu_hw_mutex_lock(id, npu_hartid());
}

static inline void wfo_mutex_unlock(uint32_t id)
{
    npu_hw_mutex_unlock(id, npu_hartid(), (volatile uint8_t *)0);
}
#endif /* WFO_MT7996_HOST_TEST */

/* -------------------------------------------------------------------------
 * 9. SRAM Object Accessors
 * ------------------------------------------------------------------------- */
static inline struct fe_tdma_desc *wfo_tdma_tx0_ring(void)
{
    return (struct fe_tdma_desc *)(g_mt7996_wfo.l2c_base + WFO_L2C_OFF_TDMA_TX0);
}

static inline struct fe_tdma_desc *wfo_tdma_rx_ring(uint32_t idx)
{
    return (struct fe_tdma_desc *)(g_mt7996_wfo.l2c_base +
        (idx ? WFO_L2C_OFF_TDMA_RX1 : WFO_L2C_OFF_TDMA_RX0));
}

static inline struct wfo_slow_tx_item *wfo_slow_tx_queue(uint32_t band)
{
    return (struct wfo_slow_tx_item *)(g_mt7996_wfo.l2c_base +
        (band ? WFO_L2C_OFF_SLOW_TX_B2 : WFO_L2C_OFF_SLOW_TX_B0));
}

static inline struct wfo_slow_rx_item *wfo_slow_rx_queue(uint32_t band)
{
    return (struct wfo_slow_rx_item *)(g_mt7996_wfo.l2c_base +
        (band ? WFO_L2C_OFF_SLOW_RX_B2 : WFO_L2C_OFF_SLOW_RX_B0));
}

static inline uint16_t *wfo_msdu_pg_free_ring(void)
{
    return (uint16_t *)(g_mt7996_wfo.l2c_base + WFO_L2C_OFF_MSDU_PG_RING);
}

static inline uint16_t *wfo_rx_bufid_free_ring(void)
{
    return (uint16_t *)(g_mt7996_wfo.l2c_base + WFO_L2C_OFF_RX_BUFID_RING);
}

static inline struct wfo_part12_item *wfo_part12_ring(void)
{
    return (struct wfo_part12_item *)(g_mt7996_wfo.l2c_base + WFO_L2C_OFF_PART12_RING);
}

static inline struct mt7996_wfdma_desc *wfo_rro_b0_ring(void)
{
    return (struct mt7996_wfdma_desc *)(g_mt7996_wfo.main_base + WFO_MAIN_OFF_RRO_BAND0);
}

static inline struct mt7996_wfdma_desc *wfo_rro_b2_ring(void)
{
    return (struct mt7996_wfdma_desc *)(g_mt7996_wfo.main_base + WFO_MAIN_OFF_RRO_BAND2);
}

static inline struct mt7996_wfdma_desc *wfo_tx_b0_ring(void)
{
    return (struct mt7996_wfdma_desc *)(g_mt7996_wfo.main_base + WFO_MAIN_OFF_TX_BAND0);
}

static inline struct mt7996_wfdma_desc *wfo_tx_b2_ring(void)
{
    return (struct mt7996_wfdma_desc *)(g_mt7996_wfo.main_base + WFO_MAIN_OFF_TX_BAND2);
}

static inline struct mt7996_ind_cmd *wfo_ind_cmd_ring(void)
{
    return (struct mt7996_ind_cmd *)(g_mt7996_wfo.main_base + WFO_MAIN_OFF_IND_CMD);
}

static inline struct mt7996_wfdma_desc *wfo_msdu_pg_ring(uint32_t band)
{
    uint32_t off = (band == 0u) ? WFO_MAIN_OFF_MSDU_PG_B0 :
                   (band == 1u) ? WFO_MAIN_OFF_MSDU_PG_B1 :
                                  WFO_MAIN_OFF_MSDU_PG_B2;
    return (struct mt7996_wfdma_desc *)(g_mt7996_wfo.main_base + off);
}

static inline struct mt7996_hw_txd_fast *wfo_txd_fast_pool(uint32_t band)
{
    return (struct mt7996_hw_txd_fast *)(g_mt7996_wfo.main_base +
        (band ? WFO_MAIN_OFF_TXD_FAST_B2 : WFO_MAIN_OFF_TXD_FAST_B0));
}

/*
 * Slow-path TXWI landing pool.  The stock blob receives this base via
 * WLAN_SET_TX_BUF_SPACE_HW_BASE, but the mt76 host never sends that op
 * (silicon-verified: txd_dram_b0_pa stays 0 through a full boot), so the
 * clean-room consumer must own its own pool or poll_tx can never run.
 */
static inline uint32_t wfo_txd_slow_pool_pa(uint32_t band)
{
    if (!g_mt7996_wfo.main_base)
        return 0u;
    return (uint32_t)g_mt7996_wfo.main_base +
           (band ? WFO_MAIN_OFF_TXD_SLOW_B2 : WFO_MAIN_OFF_TXD_SLOW_B0);
}

static inline uint16_t *wfo_tx_bufid_free_ring(void)
{
    return (uint16_t *)(g_mt7996_wfo.main_base + WFO_MAIN_OFF_TX_BUFID_RING);
}

/* -------------------------------------------------------------------------
 * 10. Inter-Module Function Prototypes
 * ------------------------------------------------------------------------- */
/* backend_mt7996_pool.c */
int  mt7996_pool_init_sram(uintptr_t l2c_base, uintptr_t main_base);
void mt7996_pool_reset_all(void);
void mt7996_pool_clear_tx_bufid_table(void);
int  mt7996_pool_alloc_rx(void);
void mt7996_pool_free_rx(uint16_t buf_id);
int  mt7996_pool_alloc_tx(void);
void mt7996_pool_free_tx(uint16_t buf_id);
int  mt7996_pool_alloc_msdu_pg(void);
void mt7996_pool_free_msdu_pg(uint16_t pg_id);
int  mt7996_part12_push(uint16_t buf_id, uint32_t meta);
int  mt7996_slow_rx_push(uint32_t band, int32_t buf_id, uint16_t pkt_len,
                         uint16_t cur_len, uint16_t foe_entry, uint8_t crsn,
                         uint8_t ppe_valid, uint8_t src_port);
int  mt7996_slow_tx_push(uint32_t band, uint32_t txd_paddr, uint32_t skb_paddr,
                         uint16_t skb_len, uint16_t token_id);

/* backend_mt7996_tdma.c */
int  mt7996_tdma_init_tx(void);
int  mt7996_tdma_init_rx(void);
int  mt7996_tdma_tx_enqueue(uint16_t buf_id, uint32_t eth_paddr, uint16_t eth_len);
int  mt7996_tdma_txdone_drain(uint32_t budget);
int  mt7996_tdma_rx_poll(uint32_t ring_idx, uint32_t budget);

/* backend_mt7996_hostadpt.c */
void mt7996_hostadpt_refresh_rings(void);
int  mt7996_hostadpt_poll_tx(uint32_t band, uint32_t budget);
int  mt7996_hostadpt_drain_rx(uint32_t band, uint32_t budget);

/* backend_mt7996_rro.c */
void mt7996_rro_init_ind_cmd_ring(uint32_t size);
int  mt7996_rro_init_msdu_pg_ring(uint32_t band, uint32_t size);
int  mt7996_rro_init_rx_ring(uint32_t band, uint32_t size);
void mt7996_rro_reset_addr_elem(uint32_t elem_idx);
void mt7996_rro_reset_session_table(void);
void mt7996_rro_reset_ba_session(uint32_t se_id);
int  mt7996_rro_poll_ind_part1(uint32_t budget);
int  mt7996_rro_poll_ind_part2(uint32_t budget);
int  mt7996_rro_poll_refill(uint32_t budget);

/* backend_mt7996_tx.c */
void mt7996_tx_init_ring(uint32_t band, uint32_t size);
void mt7996_tx_init_fast_txd_pool(uint32_t band, uint32_t size);
int  mt7996_tx_submit_fast(uint32_t band, uint32_t pkt_paddr, uint16_t pkt_len,
                           uint16_t token_id, uint32_t info0, uint32_t info2);
void mt7996_tx_kick_ring(uint32_t band);
int  mt7996_tx_poll_hart2(uint32_t budget);
int  mt7996_txfree_init_ring(uint32_t size);
int  mt7996_txfree_poll_hart4(uint32_t budget);

/* backend_mt7996_ctrl.c */
int  mt7996_wfo_handle_wifi_mbox(void *buf, uint16_t len);
int  mt7996_wfo_poll_hart(uint32_t hart_id);
void mt7996_wfo_boot_init(void);

#endif /* MT7996_WFO_HW_H */
