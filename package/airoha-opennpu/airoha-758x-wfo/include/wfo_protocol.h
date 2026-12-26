/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Clean-room host-shared WFO descriptor and per-station site protocol.
 *
 * The firmware plugin and the kmod-airoha-wfo host module share the same
 * structures in NPU shared SRAM.  All fields are 32-bit little-endian.
 * Host-owned configuration and firmware-owned state/counters are separated
 * by convention in each structure; every field has a single writer.
 */
#ifndef WFO_PROTOCOL_H
#define WFO_PROTOCOL_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif
#include "wfo_layout.h"

#define WFO_CTRL_MAGIC          0x57464F31u /* "WFO1" */
#define WFO_PROTO_VERSION       1u

/* npu_wfo_site.flags */
#define WFO_SITE_F_VALID        (1u << 0)
#define WFO_SITE_F_LIMIT_EN     (1u << 1)
#define WFO_SITE_F_TARGET_EN    (1u << 2)
#define WFO_SITE_F_DELAY_EN     (1u << 3)

/* Interface-type policy constants matching Linux NL80211_IFTYPE_*.
 * AP_VLAN frames (WDS/Mesh 4-addr child interfaces) must always fall back to
 * the Linux software bridge to prevent ARP/TX stalls. */
#define WFO_IFTYPE_UNSPECIFIED  0u
#define WFO_IFTYPE_AP_VLAN      4u
#define WFO_STA_F_AP_VLAN       (1u << 16)

/* npu_wfo_tx_desc.flags */
#define WFO_TX_F_VALID          (1u << 0)
#define WFO_TX_F_HOST           (1u << 1) /* frame came from host path */
#define WFO_TX_F_MGMT           (1u << 2) /* management/control frame */
#define WFO_TX_F_NO_DROP        (1u << 3) /* exempt from AQM/limit */
#define WFO_TX_F_LARGE          (1u << 4) /* > 2 KiB, jumbo pair */

/* npu_wfo_tx_desc.status / rx_desc.status */
#define WFO_DESC_PENDING        0u
#define WFO_DESC_ACCEPTED       1u
#define WFO_DESC_DROP_LIMIT     2u
#define WFO_DESC_DROP_AQM       3u
#define WFO_DESC_UNSUPPORTED    4u
#define WFO_DESC_INVALID        5u
#define WFO_DESC_EMITTED        6u
#define WFO_DESC_EMIT_FULL      7u

/* Descriptor forwarding hints encoded in flags[15:8]. */
#define WFO_TX_F_SRC_FPORT_SHIFT 8
#define WFO_TX_F_SRC_FPORT_MASK  (0xFu << WFO_TX_F_SRC_FPORT_SHIFT)
#define WFO_TX_F_QID_SHIFT       12
#define WFO_TX_F_QID_MASK        (0x7u << WFO_TX_F_QID_SHIFT)
#define WFO_RX_F_DST_FPORT_SHIFT 8
#define WFO_RX_F_DST_FPORT_MASK  (0xFu << WFO_RX_F_DST_FPORT_SHIFT)

/* Per-station site.  Host configures the first eight fields; the firmware
 * owns first_above_us..aqm_drops; the host/hook increments done on each
 * tx-done report.  A host write to configuration must set the site invalid,
 * update, then set valid again. */
struct npu_wfo_site {
    uint32_t valid;
    uint32_t flags;
    uint32_t limit_frames;
    uint32_t target_frames;
    uint32_t interval_us;
    uint32_t delay_us;
    uint32_t min_q;
    uint32_t small_len;
    /* firmware-owned CoDel / queue state */
    uint32_t first_above_us;
    uint32_t drop_next_us;
    uint32_t count;
    uint32_t dropping;
    uint32_t above;
    uint32_t oldest_us;
    uint32_t sent;
    uint32_t done;            /* host/hook increments */
    uint32_t limit_drops;
    uint32_t aqm_drops;
    uint32_t last_drop_us;
    uint32_t reserved[5];
};
_Static_assert(sizeof(struct npu_wfo_site) == 96, "wfo site is 96B");

/* Ring descriptor, TX (host fills, firmware consumes). */
struct npu_wfo_tx_desc {
    uint32_t cookie;
    uint32_t data_ptr;       /* NPU physical address, informational */
    uint32_t len;
    uint32_t sta_id;
    uint32_t flags;
    uint32_t seq;
    uint32_t status;         /* firmware writes WFO_DESC_* */
    uint32_t done_seq;       /* firmware writes seq when processed */
};
_Static_assert(sizeof(struct npu_wfo_tx_desc) == 32, "wfo tx desc is 32B");

/* Ring descriptor, RX (host fills with WED/RRO-derived generic entries). */
struct npu_wfo_rx_desc {
    uint32_t cookie;
    uint32_t data_ptr;
    uint32_t len;
    uint32_t sta_id;
    uint32_t flags;
    uint32_t seq;
    uint32_t status;
    uint32_t done_seq;
};
_Static_assert(sizeof(struct npu_wfo_rx_desc) == 32, "wfo rx desc is 32B");

struct npu_wfo_ctrl {
    uint32_t magic;            /* WFO_CTRL_MAGIC, firmware sets at init */
    uint32_t version;
    uint32_t wifi_profile;     /* 0 = none, 1 = MT7992 (Eagle), 2 = Kite */
    uint32_t flags;
    /* TX generic ring: host owns tail, firmware owns head. */
    uint32_t tx_head;
    uint32_t tx_tail;
    uint32_t tx_enabled;
    uint32_t tx_max_outstanding;
    /* RX generic ring. */
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_enabled;
    uint32_t rx_reserved;
    /* firmware counters */
    uint32_t tx_accepted;
    uint32_t tx_drop_limit;
    uint32_t tx_drop_aqm;
    uint32_t tx_invalid;
    uint32_t rx_processed;
    uint32_t rx_invalid;
    uint32_t tx_drop_nodrop;
    uint32_t reserved0;
    /* capability masks: bit n corresponds to wfo_ring_id bit n */
    uint32_t supported_rings;
    uint32_t unsupported_rings;
    /* BA / RRO software session summary counters (mirrors g_ba_table) */
    uint32_t ba_active_sessions;
    uint32_t ba_add_ok;
    uint32_t ba_add_err;
    uint32_t ba_del_ok;
    uint32_t ba_flush_count;
    uint32_t reserved[31];     /* keeps sizeof(struct npu_wfo_ctrl) == 232B */
};
_Static_assert(sizeof(struct npu_wfo_ctrl) == 232, "wfo ctrl is 232B");

/* Ring identifiers used by the WFO mailbox RING_CFG command. */
enum wfo_ring_id {
    WFO_RING_GENERIC_TX = 0,
    WFO_RING_GENERIC_RX = 1,
    WFO_RING_SILICON_EAGLE_RXDMAD = 0x100,
    WFO_RING_SILICON_EAGLE_RX0 = 0x101,
    WFO_RING_SILICON_EAGLE_RX1 = 0x102,
    WFO_RING_SILICON_EAGLE_TX0 = 0x103,
    WFO_RING_SILICON_EAGLE_TX1 = 0x104,
    WFO_RING_SILICON_EAGLE_TX_DONE = 0x105,
    WFO_RING_SILICON_EAGLE_MSDU_PAGE = 0x106,
    WFO_RING_SILICON_KITE_RX = 0x200,
    WFO_RING_SILICON_KITE_BA = 0x201,
    WFO_RING_SILICON_KITE_REORDER = 0x202,
    WFO_RING_SILICON_KITE_TDMA = 0x203,
    WFO_RING_SILICON_INODE = 0x204,
};

/* Firmware capability bits returned by GET_CAPS / stored in ctrl. */
#define WFO_CAP_GENERIC_TX          (1u << 0)
#define WFO_CAP_GENERIC_RX          (1u << 1)
#define WFO_CAP_SITE_QLIMIT         (1u << 2)
#define WFO_CAP_SITE_CODEL          (1u << 3)
#define WFO_CAP_SILICON_RRO         (1u << 31) /* never set: unverified */

/* Mailbox commands on MFUNC_WIFI (payload starts with struct wfo_cmd). */
enum wfo_cmd_id {
    WFO_CMD_GET_CAPS = 0,
    WFO_CMD_RING_CFG = 1,
    WFO_CMD_SITE_SET = 2,
    WFO_CMD_SITE_GET = 3,
    WFO_CMD_SITE_RESET = 4,
    WFO_CMD_GET_STATS = 5,
    WFO_CMD_BA_ADD = 6,
    WFO_CMD_BA_DEL = 7,
    WFO_CMD_BA_FLUSH = 8,
    WFO_CMD_BA_STATS = 9,
};

enum wfo_ring_action {
    WFO_RING_ACTION_DISABLE = 0,
    WFO_RING_ACTION_ENABLE = 1,
};

/* Request layout inside airoha_npu_mbox_slot.payload (240 bytes available). */
struct wfo_cmd {
    uint32_t cmd;
    uint32_t ring_id;         /* RING_CFG */
    uint32_t action;          /* RING_CFG */
    uint32_t site_id;         /* SITE_* */
    uint32_t arg[4];
};
struct wfo_cmd_rsp {
    uint32_t cmd;
    uint32_t status;          /* WFO status code, 0 = ok */
    uint32_t detail;
    uint32_t value;
    uint32_t data[8];
};

#define WFO_ERR_OK               0u
#define WFO_ERR_EINVAL           1u
#define WFO_ERR_UNSUPPORTED_RING 2u
#define WFO_ERR_BAD_SITE         3u
#define WFO_ERR_DISABLED         4u
#define WFO_ERR_BUSY             5u
#define WFO_ERR_FULL             6u
#define WFO_ERR_EXIST            7u
#define WFO_ERR_ENOENT           8u
#define WFO_ERR_AP_VLAN          9u

/* Bounded clean-room BA (Kite) / RRO (Eagle) session state machine ABI. */
#define WFO_BA_MAX_SESSIONS      64u
#define WFO_BA_MAX_TID           15u
#define WFO_BA_MAX_WCID          1023u
#define WFO_BA_MAX_WIN_SIZE      256u
#define WFO_BA_SEQ_MOD           4096u
#define WFO_BA_FLUSH_ALL         0xFFFFFFFFu

#define WFO_BA_MODE_BA_REORDER   0u /* Kite  (MT7916 / MT7996) BA reorder */
#define WFO_BA_MODE_RRO          1u /* Eagle (MT7991 / MT7992 / MT7993) RRO */

#define WFO_BA_F_VALID           (1u << 0)
#define WFO_BA_F_AMSDU           (1u << 1)
#define WFO_BA_F_RRO_OFFLOAD     (1u << 2)

struct wfo_ba_session_op {
    uint32_t wcid;
    uint32_t tid;
    uint32_t ssn;
    uint32_t win_size;
    uint32_t mode;
    uint32_t flags;
};
_Static_assert(sizeof(struct wfo_ba_session_op) == 24, "wfo ba op is 24B");

struct wfo_ba_session_entry {
    uint16_t wcid;
    uint16_t tid;
    uint16_t ssn;
    uint16_t win_size;
    uint8_t  valid;
    uint8_t  mode;
    uint16_t flags;
    uint32_t rx_frames;
    uint32_t rx_oob;
    uint32_t last_seq;
};
_Static_assert(sizeof(struct wfo_ba_session_entry) == 24, "wfo ba entry is 24B");

struct wfo_ba_table {
    uint32_t active;
    uint32_t add_ok;
    uint32_t add_err;
    uint32_t del_ok;
    uint32_t flush_count;
    uint32_t dup_rejects;
    uint32_t full_rejects;
    uint32_t reserved;
    struct wfo_ba_session_entry entries[WFO_BA_MAX_SESSIONS];
};
_Static_assert(sizeof(struct wfo_ba_table) == 32 + (WFO_BA_MAX_SESSIONS * 24),
               "wfo ba table size");

/* SITE_SET/SITE_GET payload structures. */
struct wfo_site_cfg {
    uint32_t valid;
    uint32_t flags;
    uint32_t limit_frames;
    uint32_t target_frames;
    uint32_t interval_us;
    uint32_t delay_us;
    uint32_t min_q;
    uint32_t small_len;
};
struct wfo_site_op {
    uint32_t site_id;
    struct wfo_site_cfg cfg;
};
struct wfo_site_rsp {
    struct wfo_cmd_rsp rsp;
    struct npu_wfo_site site;
};
_Static_assert(sizeof(struct wfo_cmd_rsp) == 48, "wfo rsp is 48B");
_Static_assert(sizeof(struct wfo_site_rsp) <= 240, "site rsp fits payload");

/* Ring configuration is fixed at the shared SRAM offsets above; host only
 * enables/disables it.  No host-supplied base address is accepted because a
 * foreign DMA ring would not be reachable by the firmware without the
 * verified silicon ring programming sequence. */


/* -------------------------------------------------------------------------
 * WFO3 MT7996 telemetry snapshot.
 *
 * The MT7996 WFO backend (microkernel 0.1111+) no longer publishes the WFO1
 * npu_wfo_ctrl block at WFO_SHMEM_CTRL_OFF.  It writes a live telemetry
 * snapshot there instead; same offset, different magic/layout.  The host
 * must tell the two apart by the magic word.
 * ------------------------------------------------------------------------- */
#define WFO_MT7996_TELEM_MAGIC        0x57464F33u /* "WFO3" */
#define WFO_MT7996_TELEM_COMPAT_VER   1111u

#define WFO_MT7996_STATE_SRAM_READY     (1u << 0)
#define WFO_MT7996_STATE_RRO_ACTIVE     (1u << 1)
#define WFO_MT7996_STATE_TX_ACTIVE      (1u << 2)
#define WFO_MT7996_STATE_SLOW_ACTIVE    (1u << 3)
#define WFO_MT7996_STATE_TXDONE_ACTIVE  (1u << 4)
#define WFO_MT7996_STATE_STOP_REQ       (1u << 5)

#ifndef NPU_WFO_MT7996_TELEM_DECLARED
#define NPU_WFO_MT7996_TELEM_DECLARED
/* Byte-identical twin of the definition in npu-firmware's npu_shared.h;
 * the WFO firmware TU sees both headers, first inclusion owns it. */
struct npu_wfo_mt7996_telem {
    uint32_t magic;
    uint32_t compat_ver;
    uint32_t wifi_profile;
    uint32_t state_flags;
    uint32_t rx_buf_free;
    uint32_t rx_buf_total;
    uint32_t tx_buf_free;
    uint32_t tx_buf_total;
    uint32_t pg_buf_free;
    uint32_t pg_buf_total;
    uint32_t rro_ind_cmds;
    uint32_t rro_msdus_fast;
    uint32_t rro_msdus_slow;
    uint32_t rro_ack_sn_writes;
    uint32_t tdma_tx_enq;
    uint32_t tdma_tx_fast_free;
    uint32_t tdma_tx_ppe_miss;
    uint32_t tdma_rx_pkts;
    uint32_t tx_fast_pkts;
    uint32_t tx_slow_pkts;
    uint32_t txfree_events;
    uint32_t txfree_tokens;
    uint32_t hostadpt_tx_pkts;
    uint32_t hostadpt_rx_pkts;
    uint32_t pool_rx_fail;
    uint32_t pool_tx_fail;
    uint32_t pool_pg_fail;
    uint32_t mbox_cmds;
};
#endif /* NPU_WFO_MT7996_TELEM_DECLARED */

#endif /* WFO_PROTOCOL_H */
