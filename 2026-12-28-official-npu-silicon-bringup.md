# 2026-12-28 — Official NPU firmware stack: first end-to-end WLAN bring-up on silicon (r35 → r42)

**Board:** Gemtek XR1710G (AN7581GT + MT7996AV), kernel 6.18.68, mt76 `2026.12.11~0b717c59`.
**Headline:** the official proprietary NPU firmware (`airoha/en7581_MT7996_npu_rv32.bin`, v0.1111) driven by the mainline `airoha_npu` host driver now carries real Wi-Fi traffic on this board: 5 SSIDs, 12+ auto-reconnecting clients, stable for 15 h+ with zero `CmpltTO`, zero SER, zero WARN.
This is the first time any NPU-offload path (clean-room or official) has moved 802.11 frames through the WRDM rings on this silicon.

## Release ladder

| Ver | Change | Silicon result |
|---|---|---|
| r35 | DTS only: `&npu status=okay`, keep `airoha,npu` phandle on `wifi` | official FW boots (`NPU fw version: 0.1111`) but image-bundled clean-room autoloads (`45-airoha-npu`, `55-airoha-wfo`) fight it for NPU SRAM → boot oops loop |
| r36 | r35 + drop `AUTOLOAD` from `kmod-airoha-npu` / `airoha-758x-wfo` Makefiles (ko stays installable for manual experiments) | clean first boot, 3 BSS forwarding, no panic |
| r38 | **patch 99985** — WRDM ring buffers carry **raw PA**, not the `PA-0x80000000` bus view | host buffers finally contain real frames; frames reach `mt76_npu_rx_poll` |
| r42 | **patch 99986** — host TX ring buffers carry **`[TXD | frame]`** (WFDMA mmio contract), TXD no longer parked in the unused `desc.txwi[]` | auth/probe responses reach the air: clients associate, DHCP flows, STAs hold association overnight |

r42 is the current definitive state on the device and in `package/kernel/mt76` (`PKG_RELEASE=19`, patches 99983 SER-mask, 99985 raw-PA, 99986 TXD-inline; probe patch 99984 deleted before the final build).

**Release image** (matches device state; recovery-grade, chainloader HTTP flash):
`immortalwrt-r42-recovery.itb` — 88,691,835 B,
sha256 `89805aeddc5e7447d334c0d051b446b3ed2dc13a0873934eedb6a9120145aaf0`.
Packaging gotcha learned the hard way: rootfs stages the **stripped** ko (apk
payload differs in md5 from the `.pkgdir` build output by design) and reuses
apks/stamps aggressively — a ko-only rebuild needs
`make package/kernel/mt76/{clean,compile}` + `make package/install` +
`make target/install` (rootfs-cache lives at `build_dir/target-*/rootfs-cache-airoha*`,
NOT under `linux-<subtarget>/`).

## The three silicon facts this cost a night to learn

1. **WRDM is an on-SoC (AN7581) master — ring buffers are raw PAs.**
   The bus-view conversion (99982, `PA-0x80000000`) is only correct for the *chip-side* RRO/MIB16 masters. With bus-view addresses the WRDM still consumed descriptors (CPU_IDX/DMA_IDX advanced in lockstep) but frame writes landed 2 GiB low and were silently swallowed: host buffers read back all-zero, hostapd saw nothing. r38 raw-PA made frame contents appear. The chip-side RRO contract is fed by the official firmware itself via MIB16, outside these rings.

2. **The WRDM TX ring speaks the WFDMA mmio buffer contract.**
   `mt76_npu_dma_add_buf()` copied the TXD into `desc.txwi[]` and handed the chip a frame-only buffer. Ring forensics (one-shot `ioremap` dumper kmod, `npudump4`) showed a well-formed posted descriptor (VEND_LEN=76, LEN=329, raw-PA addr) whose buffer began with the bare `50 00` probe-response FC — no TXD anywhere near it. The chip parsed frame bytes as its TXD and dropped every host-sourced management frame: hostapd logged `did not acknowledge authentication response` forever while WRDM TX CPU_IDX==DMA_IDX advanced at line rate. r42 pushes the TXD into the skb headroom and points `desc.addr` at `[TXD|frame]`; identity stream-mapping + explicit `dma_sync_single_for_device()` over the extended range.

3. **q19/q20 are the NPU RX qids; q19 = event ring, q20 = data ring.**
   q19 entries are 64 B: `w0=tag<<16|len`, `w1`=event code (0901/090f/0970…), idle heartbeat is a fixed `00010040` pattern (~24 IRQ/s baseline — do not mistake it for posted frames). q20 data entries: `w0 = tag(0x1010/0x1410/0x1500/0x1540)<<16 | len`, w3 µs timestamp, w4 TSF-like, w7 `c0000000`, w8–w10 stats tail. `mt7996_queue_rx_skb()` silently `kfree`s any type it does not recognise (probe patch 99984 printed the dispatch inputs for the investigation; deleted before the final build).

## WRDM register crib (devmem; window = `0x1e900000 + 0x30d000 = 0x1ec0d000`)

```
0x1ec0d030          IRQ status
0x1ec0d034/038      RX-done IRQ mask, ring0/1 (BIT16/BIT17)
TX ring n: base  = 0x1ec0d080 + n*0x10   dscp_num +0x04  cpu_idx +0x08  dma_idx +0x0c
RX ring n: base  = 0x1ec0d180 + n*0x10   dscp_num +0x04  cpu_idx +0x08  dma_idx +0x0c
live: TX2=0x84A40000 (band0 data), TX3=0x85340000 (MCU), RX0=0x84A30000, RX1=0x84A34000
```
RX poll consumes `desc[tail].ctrl`: DONE=BIT(0), CUR_LEN=GENMASK(14,1); a healthy queue keeps CPU_IDX==DMA_IDX.

## Forensics kit (kept out of the tree, rebuild recipe in commit history)

- `npudump4` one-shot kmod: `insmod`, then `echo "<base> <start> <count> <stride>" > /proc/.../scan` prints ctrl/addr + buffer head of ring slots (rings are outside STRICT_DEVMEM; `/dev/mem` is dead, a kmod is the only way in).
- Dispatch probe patch 99984 (q19/q20 12-word dumps) — temporary, removed in r42.

## Operational notes

- Device LAN is on **192.168.50.1/24**; the Mac debug host sits on **lan4** which is *added to br-lan* (`uci add_list network.@device[0].ports='lan4'`, persisted) — lan4 is the WAN port in the repo design, so the device currently has no upstream while the Mac occupies it.
- `direct_rrm=1` is set on all 5 wifi-ifaces (vendor FW RRM proxy); kept.
- Reboots: `echo b > /proc/sysrq-trigger` only — `busybox reboot -f` hangs the shutdown path on this image and *does not reboot*.
- npu.c lives in **mt76.ko (`kmod-mt76-core`)**, not mt7996e.ko — hotswap the right ko and always verify md5 after push (an empty `nerdctl cp`+`cat` once zeroed `/lib/modules/.../mt76.ko`; two-stage extract `nerdctl cp` → `cat` from the VM layer is mandatory).

## Acceptance evidence (r42, fresh boot T≈207 s)

```
SSID count ................ 5 (Akuo105 ×2, Akuo105_Wi-Fi5, Akuo1052, Akuo105-6G)
AP-STA-CONNECTED (logread) . 35 events since boot; 12 stations currently associated
assoc rates ............... HE-MCS 8 / VHT-MCS 9 80MHz (real air rates, not fallback)
dmesg cut-here WARNs ...... 0     AER CmpltTO .. 0     SER recovery .. 0
probe traces (deleted) .... 0     MemFree ........ 1.6 GB (no leak after 15 h soak)
```

## Post-recovery mandatory step: restore the factory calibration volume

Chainloader HTTP recovery reformats the UBI and recreates `factory`
(data_bytes=0) on EVERY flash - the r35/r36/r42 recovery flashes each wiped it.
Symptoms of the empty volume (fixed 2026-12-29): dmesg `eeprom load fail, use
default bin` + `eeprom tx_power zeros detected`, WiFi BSSIDs from the shipped
default bin (00:0C:43:26:60:1x), bridge MAC 00:AA:BB:01:23:40 (U-Boot default).
Original calibration was never lost: vendor DSD partition (mtd2 backup
`~/Desktop/xr1710g-boot-backup-20261114/mtd2-backup.bin`) -> 64 KiB volume
image `/tmp/www/factory_vol.bin` (sha256
`65029276f587e48b5dfa9921aa34eca28c2410901c1458b69654b767d53bcfae`, layout
matches the shipped DTB: eeprom@0x0 0x1e00, wan_mac@0x5000, lan_mac@0x6000).

One-line restore after any http_recovery flash (factory = ubi0_3 on this unit,
verify with `ubinfo -a` before writing):

```sh
wget -q http://<mac-ip>:8000/factory_vol.bin -O /tmp/factory_vol.bin && \
  sha256sum /tmp/factory_vol.bin && \
  ubiupdatevol /dev/ubi0_3 /tmp/factory_vol.bin && \
  ubinfo -d 0 -n 3 | grep -i "data bytes"   # must read 65536
```

Verified restore: dmesg eeprom warnings gone, phy0.0-ap0 MAC becomes
00:58:28:D7:3D:19 (factory lan_mac+1).  Cosmetic residue: bridge/lan MAC stays
00:AA:BB:01:23:40 - the chainloader injects `mac-address` DT properties on the
gdm nodes and `of_get_mac_address()` prefers them over nvmem cells; pin via
`uci set network.@device[0].macaddr=...` if it must match factory.

## Open threads

- Formally re-validate pure-host fallback (`npu_enable=0` in `64-mt76`) against r42 image.
- Bench throughput (ixia/iperf) host-path vs NPU-path to quantify the offload win.
- Upstream: 99985 + 99986 are candidate fixes for the mt76 airoha NPU series as-is; 99983 (SER mask) is board policy.
