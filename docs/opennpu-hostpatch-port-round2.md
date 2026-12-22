# crysister host-patches — round 2 (2026-12-22)

All work done in the container build tree
`/work/repo/build_dir/target-aarch64_cortex-a53_musl/linux-airoha_an7581/linux-6.18.66`
and flashed to the XR1710G.  Build: `a17cec706a20cef6dad7254bde8623ec97c4253eabb185b08c2b5cd998bb0eb3`
(`k66-ap-opennpu-hostpatches3-20261222.itb`).

## Ported and compiled

Host-patches from `crysister/airoha-758x-packages/host-patches/immortalwrt-6.18`
(973/974/999-wfo/991/995 standalone were round 1):

| patch | note |
|---|---|
| 975-net-phy-realtek-rtl8261n-recovery | clean |
| 977-net-dsa-mt7530-pre-deassert-phy-reset-gpios-before-mdio-scan | clean; removed duplicate helper copied in by our tree |
| 986-01-net-airoha-fix-an7581-lan-fastpath | clean |
| 999-zzh-pwm-airoha-ext-gpio-and-hw-breathing-engine | clean |
| 999-zzi-ptp-airoha-an7581-central-tod-1pps-phc | clean; new CONFIG_PTP_1588_CLOCK_AIROHA=y |
| 999-zzj-soc-airoha-dying-gasp-and-pbus-rbus-monitor | clean; CONFIG_AIROHA_DYING_GASP / AIROHA_BUS_MON |
| 976-net-pcs-airoha-extend-manual-rx-calib-to-E2-silicon | added pcie compat to existing E2 threshold |
| 986-02-net-airoha-reset-cached-state-before-rebinding-flow | applied |
| 995-net-airoha-fix-standalone-ppe-l2b-and-gdm3-role | BIND promotion hunk already present; added `airoha_xpon_owns_gdm2` condition in WAN-role logic |
| 998-01-netfilter-flowtable-trim-l2-padding | 2 call-site hunks adapted (`nf_flow_ip_len` checks) |
| 999-zzc-net-phy-realtek-rtl826x-stability | 1 hunk rejected (hunk 11) — needs follow-up |
| 999-zzg-net-pcs-airoha-an7581-pma-eye-txfir-prbs-debugfs | adapted; needed `port->lock`, `link_speed`, `config_error` fields (from 986-06) |
| 999-zzl-net-phy-realtek-add-rtl826x-led-support | applied |
| 986-06-net-pcs-airoha-recover-hsgmii-rx-lock | adapted: pcs-recovery struct/fields/prototypes, Makefile, link_up arm call |
| 986-07-net-airoha-refuse-HW-programming-on-cross-ingress-L2-collision | adapted: ingress var, l2 claim guard, e->ingress_dev_idx/stamp |
| 990-airoha-soc-bus-xpon-datapath | adapted: `airoha_ppe_init_upd_mem_port()`, soc_bus include |
| 999-z-net-airoha-pse-fc-and-br-fdb-refresh | adapted: if_bridge include + br_refresh locals |
| 981-net-airoha-ppe-support-bridge-fdb-port-offload | adapted: `airoha_ppe_resolve_bridge_port` use in entry_prepare (+slave_dev dev_put) |
| 960..967 netfilter/bridge series | 960-964,966,967 clean; 965 missing includes added |
| 999-zzb-net-airoha-10g-eth-stability | adapted: qos channel helper, dev_stop/link_down evict, TSO guard, evict decl, pcs include; skipped open-path hunk and spinlock hunk (we use mutex) |
| 999-zzf-net-airoha-unlock-multi-gdm-lro-32k-wan-wred-aqm | adapted: qdma LRO fields, debugfs lro/qdma_aqm/egress_rates registration, REG_QDMA_DBG_AGING_DROP_NUM |
| 999-zza-net-pcs-airoha-10g-stability | partial: pcs-an7581 9/10 hunks rejected; common.c damage hand-fixed (rate_adapt signature, an_restart tail); `airoha_pcs_set_pause` exported |

## Tried and reverted (too diverged; need dedicated follow-up)

- `999-zze-hwrng-airoha-trng-sha-drbg-burst-and-health-recovery` — 7/12 hunks conflict; reverted.
- `972-airoha-pcs-an7581-rate-adaptation` — superseded by 999-zza; reverted.
- `999-zze`/`999-zza` partial residues: check pcs-an7581 eye-scan hunks if the PCS debugfs is wanted.

## Not attempted yet

- 970-airoha-npu-direct-firmware-safe-mailbox (in-tree NPU driver now unused)
- 999-zzk-net-airoha-gdm2-mbi-watchdog-and-retire
- 999-zzm-net-airoha-ppe-10g-lan-direct-fastpath
- 999-zzn-net-airoha-ppe-macvlan-lmin-updmem
- 998-net-airoha-xpon-dram-foe-evict-and-epon-etype

## Already equivalent (from our own 9999-xx / pwrt port)

979, 980, 982-01, 982-02, 986-02, 997, 993, 989, 994, 971, 978, 983, 984,
985, 986-03, 988, 992.

## Other fixes done this round

- `kmod-airoha-npu` AUTOLOAD changed `AutoProbe` → `AutoLoad,45`: loads before
  `55-airoha-wfo` (boot log: npu Hart 0 ready at 16.98s, wfo at 17.08s —
  though wfo still reports firmware_ready=0; its `airoha_wfo_ready()` reads
  the WFO shmem control magic which is not set).
- `target/linux/airoha/an7581/config-6.18`: CONFIG_PTP_1588_CLOCK_AIROHA=y,
  CONFIG_AIROHA_DYING_GASP=y, CONFIG_AIROHA_BUS_MON=y.
- kernel config: CONFIG_PACKAGE_airoha-soc-specs/airoha-npu-firmware/
  kmod-airoha-npu/kmod-airoha-wfo = y (container .config).

## Live state after flashing (20:33 CST)

- `airoha-npu-clean 1e800000.npu: Hart 0 ready`, 8 harts, fw 50436 B (MT7996)
- `airoha-wfo: mapped shared SRAM, firmware_ready=0`
- debugfs `/sys/kernel/debug/ppe/`: bind bind_rate config egress_rates entries lro qdma_aqm summary
- ppe summary: IPv4 5T 2..N total, bound 0 (still)
- no Oops, no timeouts, load ~1.2-1.7, Wi-Fi stations 5 (2.4G client reconnecting)

## Reproducibility caveat

The round-2 kernel changes live in the container build tree only.  They were
applied by editing the patched kernel source directly (many hunks needed
manual adaptation), so the Mac repo does not yet contain regenerated
`9999-80-*` patch files for this round.  Rebuilding from a clean repo needs
the round-2 patch series regenerated from the container tree.
