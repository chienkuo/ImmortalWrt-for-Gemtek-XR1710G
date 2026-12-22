<!-- SPDX-License-Identifier: GPL-2.0-only OR MIT -->
# airoha-758x-wfo

Standalone clean-room Wi-Fi Offload (WFO) companion repository for the Airoha
AN7581 / AN7583 / AN7552 Open SoC Enablement Stack.

- **Zero binary assets**: 100% clean-room C11 source (`GPL-2.0-only` host kmod,
  `GPL-2.0-only OR MIT` NPU firmware plugin).
- **Decoupled by design**: Wi-Fi-less PON prototypes build `airoha-npu-firmware`
  with `WIFI=NOWIFI` (linking only the ~300 B `app_wfo_stub.c` in
  `airoha-758x-packages`). Wi-Fi 7 boards add this repository as a feed and
  pass `WFO_DIR=../airoha-758x-wfo` with `WIFI=MT7996` / `WIFI=MT7992`.
- **Pluggable silicon backend ABI**: See `include/airoha_wfo_backend.h` and
  `docs/wfo-backend-integration.md` for plugging in open-source Kite
  (MT7916/MT7996) or Eagle (MT7991/MT7992/MT7993) offload backends.

## Host Unit Tests

```sh
make -C tests run
```
