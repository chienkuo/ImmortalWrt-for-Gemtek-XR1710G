# crysister 尾批移植（2026-12-26）

crysister 三仓库停更于 2026-12-22 13:36 UTC。本批移植其停更前最后一组提交：
`crysister/airoha-758x-immortalwrt` `dd4b36f11a0a`（999-zzo / 999-zzp / 999-zzq）。
此前 `4bca5ad6ab0` 已同步同批 packages 变更（dpi_main、soc-ctl、soc-specs），
本次补齐内核半。

| crysister | 本地 | 适配 |
|---|---|---|
| 999-zzo xPON NBOQ/OMCI MIC | `9999-82-net-airoha-xpon-tcont-nboq-and-omci-mic-idx.patch` | msg1 无 ACNT 字段，仅加 NBOQ=tcont 行；qid bit7→MIC_IDX 与 !oam offload 守卫原样 |
| 999-zzp TX busy/PSE 读 | `9999-83-net-airoha-tx-busy-before-skb-mutation-and-pse-wr.patch` | 重构进本地 `airoha_dev_xmit_common()`：capacity+flushing 检查（含 xmit_more doorbell flush）前移到所有 skb 变异（DSA tag pull / TSO csum 重写 / PON padding）之前；`airoha_get_dsa_tag()` 改 int + `pskb_may_pull`；PON pad 失败路径补 `spin_unlock` |
| 999-zzq QoS QID→PPE | `9999-84-net-airoha-ppe-flow-prio-to-foe-qid.patch` | 仅移植 FLOW_ACTION_PRIORITY→`AIROHA_FOE_QID` 半（HNAPT / IPv6 5T，经 `airoha_ppe_foe_entry_prepare` 之后覆写 hwe data）。**ACNT-target 半未移植**：本树无 `airoha_ppe_apply_acnt_target()`/DPI ct-mark ACNT 基础设施，`AIROHA_ACNT_TGT_HAS_QID` 系列一并舍弃 |

## 与上游合并同批的 6.18.68 补丁修复

上游 merge（6.18.66→6.18.68 + AN7589 subtarget）后，以下补丁在排练树上重生成：

- `pending-6.18/675-07`：`nf_ct_bridge_pre` 上游已把 `return NF_ACCEPT` 改
  `goto invalid`/`NF_DROP`；本地 hunk 8 按 pre-state（`skb_ip_totlen`）重生成，
  保留 `do_not_track` 出点并让 `invalid:` 走同一恢复路径。
- `patches-6.18/204`：上游 AN7589 系列新增 `gpio_request_enable`
  （`airoha_pinmux_gpio_request_enable`，IOMUX SoC 专用）。合并语义：
  该函数在无 IOMUX 的 SoC 上分派到本地 `airoha_pinmux_request_gpio`
  （force-GPIO），二者共存；`num_irq_pins` 与 `force_gpio_ranges` 字段并存。
- `patches-6.18/267-01`：265（本地）把 `device_reset` 改为
  `device_reset_optional`，在 pre-state 上重生成后 3/3 干净。
- `patches-6.18/9999-80`：pwm 按 611-03（AN7589 SoC-data 化）重适配——
  `struct airoha_pwm` 保留 `soc` 字段并新增 `dev/lock`；`MAX_CHANNELS` 扩到
  65 后 `EN7581_PWM_NUM_CHANNELS` 随之扩大（扩展 GPIO 通道即为该补丁目的）；
  `get_state` 用已有 `airoha_pwm_flash_enabled()`（EXT 感知）替代原手工 mode
  检查。clk 落在 612-03 重构后的 `an7583_clk_hw_init()`。

## 验证

全新 `linux-6.18.68` 解包 → backport→pending→hack→platform 顺序
（`patch -f -p1`，同 OpenWrt quilt.mk）：**931/931 全过，0 失败**
（928 存量 + 9999-82/83/84）。

## 未跟进项

- `luci-app-airoha-qos`（Q0..Q7 cockpit 遥测）为整包，依赖其 DPI ct-mark
  规则与 ACNT 目标设施，本树未引入；需要时随整包评估。
- `oamd/omcid` 0.1 µW 精度改动在本仓库无对应二进制（无 airoha-pon-control
  包）；soc-ctl 侧已同步（`TX/RX power ... uW`）。
