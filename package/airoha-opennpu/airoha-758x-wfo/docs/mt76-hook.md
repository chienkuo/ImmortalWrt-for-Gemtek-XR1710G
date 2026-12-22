<!-- SPDX-License-Identifier: GPL-2.0-only -->
# mt76-facing hook of kmod-airoha-wfo

mt76 is **not** patched and no mt76 source is copied.  The hook is the small
set of exported GPL symbols in `include/airoha_wfo_mt76.h`.  An optional
out-of-tree glue module (not part of this package) calls them from the mt76
paths that already know a station's wcid and that drain tx-done reports.

## Why this shape

LAN-to-WiFi frames on the NPU datapath never pass through the host's qdisc:
the NPU forwards them and the WiFi chip holds them until a tx token
completes.  Per-station queue limits and CoDel therefore run in the NPU
firmware, using the host-shared site table.  mt76 only needs to tell the
system about station lifecycle and completions — that is the whole hook.

## Hook contract

Call from the mt76 station-add path (after the wcid is assigned):

```c
struct airoha_wfo_mt76_sta_info info = {
    .flags = 0,
    /* zero fields use the module defaults; override per station if needed */
    .limit_frames = 8192, .delay_us = 10000, .interval_us = 100000,
    .min_q = 64, .small_len = 256,
};
int site = airoha_wfo_mt76_station_add(wcid, &info); /* 0..31 or negative */
```

Call from the station-remove path:

```c
airoha_wfo_mt76_station_del(wcid);
```

Call when the driver has drained a batch of tx-done token reports for a wcid
(the count is the number of frames completed by the chip):

```c
airoha_wfo_mt76_tx_done(wcid, frames);
```

If the glue is also the producer of host-shared descriptors (for example a
WED/RRO shim that receives generic descriptors from the firmware side), it
may submit them with:

```c
airoha_wfo_mt76_tx_submit(wcid, cookie, npu_phys_addr, len, flags);
airoha_wfo_mt76_rx_submit(wcid, cookie, npu_phys_addr, len, flags);
```

`data` is an NPU physical address; the DMA buffer stays owned by the caller
until the corresponding completion is reported.  `airoha_wfo_mt76_tx_submit`
fails with `-ENOSPC` when the 64-entry generic ring is full and with `-ENODEV`
when the ring is disabled or the firmware plugin is not ready.

`flags` uses the values from `wfo_protocol.h` (`WFO_TX_F_*` / `WFO_RX_F_*`),
including the forwarding hints in bits 15:8 (`WFO_TX_F_SRC_FPORT_SHIFT`,
`WFO_TX_F_QID_SHIFT`, `WFO_RX_F_DST_FPORT_SHIFT`).  The hook adds the `VALID`
bit itself.

## Firmware side of the hook

The WFO firmware plugin (`firmware/airoha_wfo_app.c`) consumes the generic TX
ring and site table on the TX/CoDel hart, and the generic RX ring on the
RX/WED hart.  It decides hard-limit drops, CoDel drops and accepts, then
emits accepted frames through the OpenNPU `pkt_out` descriptor ring.  The
silicon RRO/BA ring programming needed to attach a real Eagle/Kite chip is
**not** implemented — the mailbox RING_CFG command returns
`WFO_ERR_UNSUPPORTED_RING` for every silicon ring id and the capability word
marks `WFO_CAP_SILICON_RRO` as unsupported.  See the package README for the
exact limitations; treat this hook as the clean-room interface point, not as
a hardware-validated mt76 datapath.
