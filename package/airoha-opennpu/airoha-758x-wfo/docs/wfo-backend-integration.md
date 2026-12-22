<!-- SPDX-License-Identifier: GPL-2.0-only OR MIT -->
# Integrating Open-Source Wi-Fi Offload (Kite / Eagle) Backends

This repository decouples Wi-Fi Offload (WFO) from the core Airoha OpenNPU
microkernel (`airoha-npu-firmware`) and wired/xPON packages (`airoha-758x-packages`)
so Wi-Fi-less PON prototypes (such as XG2010G / headless AN7581/AN7583/AN7552
ONUs) stay minimal (`WIFI=NOWIFI`), while Wi-Fi 7 boards can plug in an
open-source offload backend without modifying the NPU microkernel.

## 1. NPU Firmware Stub Contract (`include/airoha_wfo_backend.h`)

1. Implement a `static const struct npu_wfo_backend_ops` in a single C11 file
   (e.g. `firmware/backend_kite.c` for MT7916/MT7996 or `firmware/backend_eagle.c`
   for MT7991/MT7992/MT7993).
2. Set `.abi_version = NPU_WFO_BACKEND_ABI_VERSION`, `.family = WFO_BACKEND_KITE`
   (or `WFO_BACKEND_EAGLE`), and `.caps` to the verified `WFO_CAP_*` flags.
3. Export the backend via `NPU_WFO_BACKEND_EXPORT(kite, &kite_ops);` — it is
   placed automatically into the `.npu_wfo_backends` linker section defined in
   `airoha-npu-firmware/npu_an758x.ld`.
4. Build `airoha-npu-firmware` with:
   ```sh
   make -f firmware.mk SOC=AN7581 WIFI=MT7996 WFO_DIR=/path/to/airoha-758x-wfo
   ```
   `airoha_wfo_app.c` discovers the backend at boot, merges its `caps` into
   `WFO_CTRL->supported_rings`, delegates `WFO_CMD_RING_CFG` for silicon rings
   (`0x100..0x204`), and invokes `poll_rx()` (Hart 1) / `poll_tx()` (Hart 2).

## 2. Host Dataplane Hook (`airoha_soc_bus` + `mt76`)

- `airoha-758x-immortalwrt` exports RCU-protected `airoha_register_wfo_dp_ops()`
  / `airoha_get_wfo_dp_ops()` via `999-net-airoha-wfo-bus-stub.patch`.
- `kmod-airoha-wfo` binds to the bus on module load when enabled, exposing
  `sta_add`, `sta_del`, `tx_done`, `tx_submit`, and `rx_submit` to `mt76` or
  custom host Wi-Fi drivers without patching `airoha_eth`.
