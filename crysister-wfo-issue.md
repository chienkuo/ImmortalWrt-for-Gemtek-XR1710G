# First real-hardware bring-up on Gemtek XR1710G (AN7581 + MT7996): bridge never activates; WM starves into L1 SER ~150-215 s after init

**Repo under test:** `airoha-758x-wfo` @ current HEAD (firmware binary byte-identical with our snapshot), `airoha-dataplane-core` @ HEAD, mt76 `2026.12.11~0b717c59`, kernel 6.18.68.
**Board:** Gemtek XR1710G — AN7581GT (8 RISC-V NPU harts, 2 GB RAM) + MT7996AV (Eagle BE19000), PCIe x2.
**WM firmware:** linux-firmware `mt7996_wm.bin` — `WM Firmware Version: ____000000, Build Time: 20260311120504`.
**NPU firmware:** clean-room build `npu_rv32.bin` 50436 B, sha256 `1d6a0078c4f09dbb510ffcba3bf8a5c8facc423f1971849fb2006b541d4fb5a8`, loads OK: `Hart 0 ready (magic 0x4f4e5055)`, `wfo compat npu backend ready (irqs 39..44)`.

## TL;DR

With `mt76 npu_enable=1` the WFO plugin loads and the WFO3 telemetry block is alive, but **the silicon ring workers never start**: `rro_active/tx_fast_active/slow_path_active` stay cleared because nothing ever delivers `WLAN_INODE_START_STAGE1/2` — the mainline MT7996 WM firmware does not speak the NPU handoff protocol. The host, however, has already masked the WM-owned ring IRQs on the assumption that NPU consumes them (mt76 `dma.c` NPU branch), so nobody services the chip's RX buffer pools. After ~150-215 s the WM self-triggers L1 SER (`STOP_DMA`) and the driver escalates into mcu timeout / full-reset restart storms. With `npu_enable=0` the board is completely stable.

This matches your own note in `docs/mt76-hook.md` ("the silicon RRO/BA ring programming needed to attach a real Eagle/Kite chip is **not implemented**") — but today the failure mode is silent starvation rather than a clean refusal, and it cost a full day of hardware debugging to localize. Happy to be the hardware-validation endpoint for a fix.

## Evidence

**Telemetry (WFO3, 0x1E903E80, devmem, bridge on, idle, ~3 min after boot):**

```
magic=0x57464F33 ver=0x457 profile=1 flags=0x21
rx_free=0x3FFF/0x4000  tx_free=0x1FFF/0x2000  pg_free=0x1FFF/0x2000   (pools full, nothing consumed, nothing failed)
rro_ind/rro_fast/rro_slow/rro_ack = 0    tdma_enq/tdma_ff/tdma_miss/tdma_rx = 0
tx_fast/tx_slow = 0   txfree_ev/txfree_tok = 0   hadpt_tx/hadpt_rx = 0
pool_rx_fail = pool_tx_fail = pool_pg_fail = 0
mbox_cmds: 182 -> 197 across 90 s (WM-originated mailbox traffic exists, but no stage start)
```

**Host side:** `mt76-npu.0/.1` IRQ counters stay 0 (slow-path RX never delivered once); `npu_sta_requests` 0.

**Timeline (bridge on, no clients attached):**

```
[  149] phy0 L1 SER recovery start.            <- chip self-stops (first symptom)
[  149] Message 005a0002 (seq 6) timeout       <- whatever mcu cmd was in flight becomes victim
[  156] Timeout for initializing firmware      x40  <- full-reset reload loop
[  236] Message 00130022 (survey GET_MIB_INFO) timeouts every ~43 s until next restart
```

Which mcu command surfaces as the victim is pure timing (survey `0x00130022` on one boot, BISS `0x005a0002` on another); the stall itself is WM-side starvation.

**Secondary observation:** `airoha-soc-ctl --json npu status` reports the AN7581 non-WiFi role table (hart1=dpi, hart3=sqm_dl, ...) even though the MT7996 WiFi backend is built and running — `npu_core.c` picks the role table by SoC `#else` branch, so the status view is misleading for MT7996 builds (cosmetic, but it sent us down a "is this a NOWIFI build?" rabbit hole for hours).

## Suggestions

1. **Fail closed instead of starving.** If the backend has not received `WLAN_INODE_START_STAGE1/2` within N seconds of `sram_ready`, keep/restore host ownership of the rings (or raise a loud telemetry flag + host-visible state) instead of sitting with all workers gated off. Today the contract silently assumes a WM-side partner that mainline firmware does not provide.
2. **Gate `npu_enable` on the handshake, not on plugin load.** A `WFO_CAP_SILICON_READY`-style word that flips only after stage2, checked by the host before it masks its own IRQs, would make the unsupported combination safe.
3. **Document the WM firmware requirement** (which MT7996 firmware build/version actually issues `WLAN_INODE_*`) in the README; nothing in the repo states it.
4. Fix the role-table selection for WIFI=MT7996 builds (or label the telemetry `profile` field accordingly).

## Repro

1. Build with `CONFIG_TARGET_DEVICE_...xr1710g=y` (firmware.mk `SOC=AN7581 WIFI=MT7996`), flash, boot with `mt76.npu_enable=1`.
2. `cat /proc/airoha_npu/*`, `devmem` the WFO3 block — telemetry alive, all ring counters zero, stage flags never set.
3. Wait ~150-215 s: L1 SER + restart storm. With `npu_enable=0`: stable indefinitely (verified 2.5 h idle + active clients).

We also shipped a small mt7996 host mitigation (survey MIB timeout advisory, commit 29daf19 in https://github.com/chienkuo/ImmortalWrt-for-Gemtek-XR1710G) which demotes one victim class but of course does not fix the missing handshake.
