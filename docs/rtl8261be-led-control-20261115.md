# RTL8261BE 10G 口面板灯可控性调查（XR1710G，2026-11-15）

## 结论摘要

Gemtek XR1710G 的两个 10G 电口（`wan` = gdm2/phy8，`lan2` = gdm4/phy5）各有一组
绿/琥珀 jack LED，由 RTL8261BE 的 LED 引脚直接驱动。实测结论：

* **有链路时，灯的亮/灭/闪由 PHY 内部硬件引擎决定，软件寄存器无否决权。**
  `0xd044`（LCR7 输出使能 + 极性）、`0xd040`（LCR6 闪烁位）、
  `0xd032..0xd038`（每灯速度掩码）全部写 0 并回读确认后，绿灯仍然常亮。
* **无链路时，寄存器块可以手动点灯**：把 `0xd044` 写 `0x0088`/`0x0010` 等
  （任一位 EN + 极性）即可点亮绿灯，写 `0x0000` 熄灭。即引脚 = 引擎输出 **OR**
  手动电平，寄存器只能"加光"，不能"减光"。
* **琥珀灯在 4 个 LED 索引、两种极性下都无法被手动点亮**，只跟随链路/流量
  行为，说明该灯并非由可写的 LED 寄存器块驱动。
* 这颗 PHY 是 **BE 变体**；上游 LED 支持是在 **RTL8261C / CE / D** 上验证的
  （同一份 DTS 写法在 W1700K 的 CE 上生效）。BE 的 LED 极可能是 strap/固定
  策略，寄存器块仅在引擎空闲时可用。

## 硬件与驱动拓扑

| 项目 | 值 |
|---|---|
| SoC | Airoha/EcoNet AN7581（`airoha/an7581`） |
| 10G PHY | RTL8261BE ×2，MDIO `mt7530-0:05`（lan2）、`mt7530-0:08`（wan），C45（`is_c45=1`） |
| 1G PHY | MT7530 gsw，`mt7530-0:09`（lan3）、`mt7530-0:0a`（lan4），驱动 `Airoha AN7581 PHY`（`mtk-ge-soc.c`） |
| LED 类设备 | `lan2:green/amber`、`wan:green/amber`（PHY LED，`of_phy_leds` 注册）、`lan3:*`、`lan4:*`（gsw PHY） |
| 相关补丁 | `patches-6.18/748-...wire-RTL8261BE-LED-callbacks.patch`、`749-...disable-output-when-off.patch` |
| PHY 固件 | `/lib/firmware/rtl8261n.bin`（14370 B，SerDes patch DB） |

## 已排除的控制路径

| 路径 | 做法 | 结果 |
|---|---|---|
| phylib LED 回调（748/749） | `of_phy_leds` 注册，sysfs `brightness`/trigger 写入 | 有链路时无视觉变化 |
| RTL8261x LED 区块 | `0xd032/34/36/38`（掩码）、`0xd040`（LCR6）、`0xd044`（LCR7）直接 C45 写 | 写入可回读，灯不变 |
| RTL8221 系 LED 区块 | `0xd610..0xd613 = 0x4000`（强制 link down）、`0xd000/02/04` 功能位清零 | 无变化 |
| RTL8125/8126 风格 | `0xd5c0..0xd600`、`0xd5f2..0xd5f4` 清零 | 无变化 |
| OCP 间接窗口 | 经 `0xa436/0xa438` 逐寄存器比较 | 对 `0xa4d2` 等受支持寄存器与直接访问一致；对 `0xd0xx` 返回不稳定值，不是可用镜像 |
| PHY 固件 | 解析 `rtl8261n.bin` 全部 1437 条 patch op | PHYOCP 1298 / PSDS0 92 / TOP 28 / PHY 15 / WAIT 4；**无一条写 LED 区块**，纯 SerDes 初始化 |
| MT7530 全局 LED 块 | 内核级读写 | 只服务 lan3/lan4，与 10G 口无关 |

## 关键实验（可复现）

### 1. 固定终态法（消掉时序变量）

把 `0xd044` 写成固定值并保持不动，再请现场目视确认，避免"来不及看"：

| `0xd044` | 条件 | 现象 |
|---|---|---|
| `0x0000` | 链路断开（`ethtool -s lan2 autoneg off speed 10 duplex full`） | 两灯全灭 |
| `0x0088`（EN3+POLAR3） | 同上 | **绿灯亮** |
| `0x0010`（EN0） | 同上 | **绿灯亮** |
| `0x0020`（EN1) | 同上 | **绿灯亮** |
| `0x00f0`（全 EN） | 同上 | 绿灯亮、琥珀灭 |
| `0x0000` | 链路 Up | **绿灯仍亮**（引擎接管） |
| `0xffff` | 链路 Up | 绿灯仍亮、琥珀照旧闪 |

### 2. 双 PHY 清零验证

`0xd044=0x0000`、`0xd040=0x0000`、四灯掩码 `0x0000`，两颗 PHY 均回读一致，
且 6 秒后复读未被改写；`lan2`/`wan` 链路保持 Up —— 绿灯依旧常亮，确认引擎在
EN 之外直接驱动输出级。

### 3. 链路态寄存器差分

对 `0xd000-0xd0ff` 全部 256 个寄存器在"链路 Up / 链路 Down"两种状态下各 dump
一次，相差点：

```
0xd07e  c30f -> 3000
0xd0ba  001d -> 1040
0xd0bd  0000 -> 0200
0xd0d9/da/db  796d/00ad/df41 -> 0000/0000/0000   （读不稳定的伪值）
```

LED 区块 `0xd032-0xd044` **完全不随链路变化**，说明引擎的链路判定不经过这页
寄存器；把 `0xd07e` 写成"链路断"值 `0x3000` 后灯不灭（它是状态位，不是输入）。
`0xd0d9..db` 等值与 `0xa4c0/a4ca` 混叠，属于该 MDIO 通路读不可靠的伪值，不作证据。

### 4. 供参考的测试模块

调查用的内核模块（不入库，可按需重建）：

* `rw.ko`：按 `phy/reg/val` 直接写 VEND2 寄存器并回读；
* `dump.ko`：按 `phy/from/to` dump 一段寄存器（用于状态差分）；
* `pdhold.ko`：把 PCS CTRL1 置低功耗，制造"引擎空闲"窗口（`rmmod` 恢复）；
* `ocp.ko`：经 `0xa436/0xa438` 窗口与直接访问对比；
* `ledscan.ko`：带流量采样，统计哪些寄存器在变化。

构建方式（容器 `xrbuild`，仓库 `/work/repo`）：

```sh
TC=/work/repo/staging_dir/toolchain-aarch64_cortex-a53_gcc-14.4.0_musl
KDIR=/work/repo/build_dir/target-aarch64_cortex-a53_musl/linux-airoha_an7581/linux-6.18.60
make -C $KDIR M=/tmp/rw ARCH=arm64 \
     CROSS_COMPILE=$TC/bin/aarch64-openwrt-linux-musl- modules
```

## 另一条独立问题：lan3/lan4 的"冲刷后才生效"

MT7530 gsw PHY（`mtk-ge-soc.c`）的 `an7581_phy_probe()` 没有像 MT7981/MT7988
那样调用 `mtk_phy_leds_state_init()`，导致驱动的缓存 `led_state` 全 0、而硬件
LED 寄存器仍处在开机默认（链路/活动）状态。`mtk_phy_hw_led_on_set()`/
`mtk_phy_hw_led_blink_set()` 只在缓存状态变化时才写寄存器，于是开机后第一次
"关灯"是空操作，必须先"点亮再熄灭"（冲刷）才生效。

修复：`750-net-phy-mediatek-sync-AN7581-LED-state-at-probe.patch`，在 probe 里
同步缓存，之后 uci 配置（`trigger none` + `default 0`）开机即生效。

## 后续建议

1. **10G 口**：软件层已到边界。剩余路径只有
   * 向 Realtek/方案商索取 RTL8261**BE** 的 LED/strap 说明（NDA），或
   * 硬件层改 LED strap（不可行于量产），或
   * 向上游（naoki66 / netdev）反馈：BE 变体不接受 LED 寄存器否决，
     请上游确认是否属于硬件差异。
2. **1G 口（lan3/lan4）**：按 750 补丁交付，开机即可控。
3. 若将来拿到文档：关注"引擎使能/引脚功能选择"类寄存器（而不是速度掩码、
   闪烁位），当前已证明后者不是否决开关。
