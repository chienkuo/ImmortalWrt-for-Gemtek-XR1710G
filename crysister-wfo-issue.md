# XR1710G (AN7581 + MT7996) WFO bring-up post-mortem: two independent blockers found on silicon (SRAM budget overrun; PCIe-unreachable WED ring addresses)

**Repo under test:** `airoha-758x-wfo` + `airoha-dataplane-core` (clean-room snapshot on `exp/official-npu`), mt76 `2026.12.11~0b717c59`, kernel 6.18.68.
**Board:** Gemtek XR1710G — AN7581GT (8 RISC-V NPU harts, 2 GB RAM) + MT7996AV (Eagle BE19000), PCIe gen3 x2.
**Status update:** this replaces the morning "WM starvation" hypothesis. Two hard, reproducible blockers were localized overnight with runtime evidence; one is fixed (r22), the other has a fully-understood mechanism and a designed fix (r23).

**Status 2026-12-28:** superseded as the shipping path by the official-firmware stack — see `2026-12-28-official-npu-silicon-bringup.md` (r42: 5 SSID, 12+ clients, 15 h stable). Silicon evidence since then refines Blocker 2: the *WRDM* rings are driven by an on-SoC master and take **raw PA** buffer addresses (mt76 patch 99985), while only the chip-side RRO/MIB16 masters need bus-view addresses — the official firmware programs that contract itself, which is precisely the part the clean-room stack was missing.

---

## Blocker 1 (FIXED, r22): `.npu_sram_work` + WFO_MAIN layout exceeded main SRAM; pool init silently refused

The clean-room adoption commit added the TXWI pools (WFO_MAIN_TOTAL = 0x68000) while `g_tcn` (90.7 KiB TCN scheduler state, pure software) sat in `.npu_sram_work`:

```
__sram_work_end = 0x3e81d0c0
0x3e81d0c0 + 0x68000 = 0x3e8850c0  >  main SRAM limit 0x3e878000   (480 KiB)
```

`mt7996_wfo_boot_init()` therefore refused pool init (`Main SRAM insufficient`, printed to a UART the host mutes at boot — invisible). WFO telemetry `flags` stayed `0x00000000` (SRAM_READY never set, devmem-proven). Consequences matched every observed symptom:

| Build | Failure mode |
|---|---|
| r16–r20 | RX/pg pools empty → `SET_DESC` returns FAIL → host probe aborts: `failed setting NPU wlan rx desc size` |
| r21 | `SET_DESC` made always-OK (robustness patch) → host walked to `SET_DESC(8)`; `ind_cmd` fill is the one path that skips pool alloc and bare-writes `main_base(=0)+0x10000` → hart0 bus hang: `wlan mbox timeout (ifindex 8 func 1/1)` + `hart 0 heartbeat stalled` |

**Fix (r22, commit `5d4ce12b287`):** move `g_tcn` to regular `.bss` (DRAM — it has zero DMA/host visibility requirements), + `sram_ready` fuse in `mt7996_rro_init_ind_cmd_ring()`. Post-fix ELF: guard fits with 36.5 KiB slack; on silicon `desc size` abort count = 0, telemetry flags = `0x21`, all rings come up.

## Blocker 2 (OPEN, r23 designed): chip DMA to programmed ring addresses never completes → AER Completion Timeout → MCU death on first RX

With blocker 1 fixed and the full 5-SSID config up (5 BSS AP-ENABLED, beacons fine), **the first RX traffic kills the chip ~70–80 s after wifi up**, serial console:

```
[ 57] br-lan: port 9(phy0.2-ap0) entered forwarding state     <- all 5 BSS up
[ 78.6] mt7996e 0000:01:00.0: Message 005a0002 (seq 11) timeout
[ 78.8] pcieport 0000:00:00.0: AER: PCIe Bus Error: Uncorrectable (Non-Fatal), Transaction Layer (Requester ID)
[ 78.8]   device [14c3:6899] error status/mask=00004000/00400000   [14] CmpltTO (First)
[ 78.8] mt7996e: AER: can't recover (no error_detected callback)   (x7 storm)
[ 81+ ] Timeout for initializing firmware / Firmware is not ready for download   (death loop)
```

`CmpltTO` with the **MT7996 as Requester** means: a DMA the chip issued (WFDMA/RRO descriptor fetch or frame write) received **no completion** — the programmed target address is unreachable from the PCIe path. Code cross-check:

```c
static inline uint32_t npu_sram_to_dma_phys(uint32_t va) { return va & 0x1FFFFFFFu; }
/* main_base 0x3e81d0c0+  ->  "DMA phys" 0x1e81d0c0  (ARM-view alias) programmed into WFDMA ring regs */
```

But the host bridge only lets chip traffic land where the vendor/uboot iATU/DRAM path decodes: plain DRAM DMA is proven fine (all clients flow in pure-host mode, 220 Mbps through the bridge, zero errors). The NPU-SRAM alias at `0x1e8xxxxx` evidently does not decode for chip-originated transactions → request dangles → CmpltTO → chip internal fabric wedges → WM MCU dies. The morning report's "L1 SER ~150–215 s + mcu timeout storm" is this same event class (timing depends on when first RX lands).

Note `npu_dma_phys_to_sram()` is not the inverse of `npu_sram_to_dma_phys()` (`(pa&0x1fffffff)|0x20000000`) — the address model for "what the chip should be told" was never validated against a vendor-WED reference on this SoC.

### r23 plan (in repo, our side)
Move the entire PCIe-visible region (the 416 KiB `WFO_MAIN_*` layout) from NPU main SRAM to a dedicated 416 KiB reserved-memory DRAM node handed to the firmware at `init_memory` time (same pattern as `pkt`/`ba`), keeping the `sram_ready` fuse. NPU reaches DRAM via its proven cached/uncached windows; chip reaches it via the proven DRAM path. `main_base` is already a runtime variable, so this is a plumbing change, not a redesign. Question for you: does AN7581 have a *correct* PCIe-reachable alias for NPU main SRAM (iATU/GBPA config the vendor SDK programs that we are missing)? If yes, r23 becomes a one-line conversion instead of a DRAM relocation.

## Suggestions (updated)
1. Ship the ring-base address convention for "PCIe-visible NPU SRAM" (or explicitly declare it non-visible) in docs — the current header comments invite exactly the mistake we made.
2. Fail-closed telemetry is still wanted (Blocker 1 was invisible because `boot_init` only prints to the muted UART): expose a host-readable "WFO init refused: reason" word (telemetry `flags` bit would do).
3. A host-side `wlan mbox` + AER correlation hint in mt76 (`CmpltTO` right after ring kick = wrong ring base) would have saved a full day.

## Repro (r22, current HEAD of exp/official-npu)
1. Flash `xr1710g-r22-expt.itb` (sha256 `d64f430f…bacc`), boot: probe clean (`desc size`=0), telemetry `flags=0x21`, 5 SSIDs up.
2. Associate any client and generate one packet of RX → within ~80 s: `Message timeout` + `AER CmpltTO (14c3:6899)` storm + firmware-download death loop; requires reboot.
3. `mv /etc/modules.d/45-airoha-npu /etc/modules.d/55-airoha-wfo /root/` + reboot: pure-host mode is stable indefinitely (30-min soak: 5 SSID, 5 clients, 0 SER / 0 timeouts / 0 beacon loss; plus 2.5 h historical).
