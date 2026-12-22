<!-- SPDX-License-Identifier: GPL-2.0-only -->
# luci-app-airoha-npu

Native LuCI cockpit (JavaScript view + rpcd/ucode backend) for the Airoha
OpenNPU RV32 cluster (6 harts on AN7583, 8 harts on AN7581).

## Features

- Live per-hart dashboard built from `airoha-soc-ctl --json npu status`
  (`ready_magic` plus the `harts[]` array with `hart`, `online`, `clock_on`,
  `heartbeat`, `role`, `faults`, `app`).
- Heartbeat activity sparkline: the per-poll delta of the firmware heartbeat
  counter, computed in the browser from real samples; no synthetic load
  percentage is invented.
- Per-hart role hot switch (`npu set-role <hart> <role>` with the role numbers
  from `airoha_npu_role`: 0 Off, 1 Supervisor, 2 Wi-Fi RX / WED, 3 Wi-Fi TX +
  CoDel, 4 xPON DBA & OAM, 5 Tunnel and IPv6, 6 IPTV M2U / FQ-CoDel, 7 SQM,
  8 TR-471 / custom).
- Single-hart reset (`npu reset <hart>`) and a self-test that resets one hart
  and verifies that its heartbeat advances within 15 seconds.
- Idle-core clock and power savings: per-hart power on/off
  (`npu set-power <hart> 0|1`) and a bulk action that powers off every hart
  whose role is Off while its clock is still on.
- Explicit `unavailable` rendering when `airoha-soc-ctl` is missing, fails or
  returns invalid JSON.

## Backend contract

The rpcd ucode plugin `/usr/share/rpcd/ucode/luci.airoha-npu` exposes the ubus
object `luci.airoha-npu` with the methods `overview`, `setRole`, `resetHart`
and `setPower`. It invokes `airoha-soc-ctl --json ...` as documented in
`docs/COMMON_CONTRACT.md` and normalises the JSON response, accepting the
attribute aliases from `airoha-soc-specs/include/airoha_netlink_uapi.h`.

`npu status` is expected as `{"ready_magic":<u32>,"harts":[...]}`; a bare
array of hart records is also accepted. `set-role`, `reset` and `set-power`
must answer `{"ok":true}` or `{"ok":false,"error":"..."}` with `--json`.

## Validation

Static validation only: JSON parse, `node --check` for the view, `ucc -o` for
the ucode backend, `msgfmt -c` and `po2lmo` for the catalog. The view was not
exercised in a browser against real hardware or a real `airoha-soc-ctl` binary.
