# XR1710G wan 链路在 ONT 重启后不自动恢复（2026-12-13）

## 现场

215.1（ONT）在 18:15:34 左右重启，215.2（XR1710G AP）的 wan 跟随掉链后**没有真正恢复**，
PHY 日志显示 2.5G link up，但数据面不通，直到 18:20:57 人工拔插 wan 网线才恢复。

AP 侧 logread 还原：

```
18:15:34.438 Link is Down                                   ← ONT 重启开始
18:15:38.571 pulsed RTK SerDes flow_s ... after copper AN
18:15:38.581 wan: Link is Up - 2.5Gbps/Full
18:15:40.638 RTK SerDes carrier recovered after 1 flow_s pulse(s)
18:15:53.157 Link is Down
18:15:58.371 pulsed RTK SerDes flow_s ... after copper AN
18:15:58.381 wan: Link is Up - 2.5Gbps/Full
18:15:59.397 Link is Down                                   ← 这次 pulse 已过期
18:16:07.678 wan: Link is Up - 2.5Gbps/Full                 ← 本轮 AN 之后没有新 pulse
18:16:08.728 RTK SerDes carrier recovered after 1 flow_s pulse(s)  ← 记的是 18:15:58 的旧 pulse
   …… 4.5 分钟 link up / carrier up 但数据不通，kernel 无其他日志 ……
18:20:57.834 Link is Down                                   ← 拔插
18:21:00.967 pulsed RTK SerDes flow_s ... after copper AN    ← 新 AN 后的 fresh pulse
18:21:00.977 wan: Link is Up - 2.5Gbps/Full
18:21:02.034 RTK SerDes carrier recovered after 1 flow_s pulse(s)
```

## 根因（744 补丁的状态机缺陷）

`744-net-phy-realtek-reapply-RTK-SerDes-after-aneg.patch` 的
`rtl826x_read_status()` 在 `!phydev->link` 分支里只在 `IDLE` 状态重置状态机：

```c
if (!phydev->link) {
        if (priv->rtk_serdes_state == RTL826X_RTK_SERDES_IDLE) {
                priv->rtk_serdes_state = RTL826X_RTK_SERDES_PULSE;
                ...
        }
        ...
}
```

当 link 在 `RELEASE`/`CHECK_CARRIER`（有 pulse 未结清）时掉线，状态被保留；下一次
link-up 直接 `RELEASE → CHECK_CARRIER`，看到 `netif_carrier_ok()` 就打印
"recovered after 1 flow_s pulse(s)" 并回到 IDLE——**这一轮 copper AN 之后没有重新
施加 flow_s 调优**。而该补丁的前提正是 copper C45 AN 会作废已调优的 flow_s 值，于是
出现"carrier up、数据面死"的窗口（与 18:15:59 掉线 + 18:16:07 上线完全对应）。

## 修复

1. **驱动层（主修）**：扩展 744 补丁，carrier 只允许由**最近一次 copper link-down
   之后**发出的 pulse 来"credit"；检测到 AN restart 后先补发一次 pulse 再接受 carrier，
   每个 episode 最多补发 4 次（防止 pulse 自身扰动 link 导致无限重试）。
   正常 probe/单次 flap 仍只发一次 pulse。
2. **兜底（可选，默认关闭）**：`xr1710g-wan-watchdog` 服务——仅当 wan carrier 持续
   up ≥20 s 且直连网关（192.168.215.1）不可达 ≥60 s 时，flush FDB + bounce wan
   （等价于软件拔插），冷却 300 s、每 boot 最多 6 次；仅在 `gemtek,xr1710g*` 上启用，
   默认 `enabled=0`，需要时用 uci 打开。

新增/修改文件：

```
M target/linux/airoha/patches-6.18/744-net-phy-realtek-reapply-RTK-SerDes-after-aneg.patch
A target/linux/airoha/an7581/base-files/usr/sbin/xr1710g-wan-watchdog
A target/linux/airoha/an7581/base-files/etc/init.d/xr1710g-wan-watchdog
A target/linux/airoha/an7581/base-files/etc/uci-defaults/31-xr1710g-wan-watchdog
```

## 验证

- 744 新补丁在真实补丁序列中 `make target/linux/prepare` RC=0；
- `realtek_main.c` 用 OpenWrt GCC 14.4.0 aarch64 交叉工具链单文件编译通过，
  `checkpatch.pl` 0 error / 0 warning；
- 状态机模型按 log 时间戳回放：旧代码 credit 过期 pulse，新代码在 credit 前补发
  re-apply pulse；
- 待验证（需要用户同意）：刷入新固件后重启 215.1、不碰 AP 网线，观察
  `logread -f | grep -E "RTL8261|wan: Link"` 应出现
  "copper AN restarted after flow_s pulse 1, re-applying (1)" 并自动恢复。
