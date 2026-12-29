# clean-room OpenNPU 上硅实测（XR1710G，r43/r44/r45，2026-12-29）

对象 = crysister clean-room 栈：`kmod-airoha-npu`(airoha_npu_clean.ko) + `kmod-airoha-wfo` +
`airoha-npu-firmware`(npu_rv32.bin/npu_data.bin) + `airoha-soc-ctl` + LuCI `airoha_accel` 页。
不是官方 `en7581_MT7996_npu_rv32.bin` blob 栈。

## 终态（r45 = 当前在役镜像）

**开机全自动，零人工干预**：

| 时刻 | 事件（dmesg 实抓） |
|---|---|
| ~15s | mt76/mt7996e probe → MT7996 固件 host 路径正常起来（5 SSID） |
| ~90s | `90-airoha-npu` → `wfo-main ring PA 0x10e0e000` → **`Hart 0 ready (magic 0x4f4e5055)`** → `OpenNPU host driver: 8 harts, fw 51268 bytes, slot pool 256x256` |
| +2s | `91-airoha-wfo` → `mapped shared SRAM, firmware_ready=1` |
| 之后 | `/proc/airoha_npu/{hw,sched,tcn,tcn_infer,wlan_mbox}` 全量；`airoha-soc-ctl --json npu status`：8 hart 全在线、`wifi_profile=1(mt7996)`、`cap_mt7996_wfo=1`、`wfo_ver=1119`、hart1=`wfo_rx`/hart2=`wfo_tx`/hart7=`tunnel`；LuCI airoha_accel 页（rpcd `luci.airoha-npu overview` → `has_npu:true, ready_magic:1330532437`）显示完整角色表 |

DTS 翻转（`an7581-gemtek_xr1710g-ubi.dts`）：`&npu status="disabled"`（mainline+官方 blob 不再占
簇，dmesg 无 `NPU fw version: 0.1111`）+ `&wifi0 { /delete-property/ airoha,npu; }`（common.dtsi 加
`wifi0:` 标签）。factory 校准卷全程未动（data_bytes=65536，`use default bin`=0）。

## 已证实的边界：WFO 数据面未通（独立 blocker）

控制面 100% 通，但 `wfo_rro_msdus_*`/`wfo_tx_active` 等转发计数在任何路径下均为 0。
三条路径的实测结果：

1. **boot 时先挂 NPU 再跑 WiFi（r44：AUTOLOAD 45/55 < 64-mt76）→ 失败，已回退**。
   mt76 probe 成功进入 NPU 模式（`NPU version: 0.1119`、WRDM `npuq wr` 已写），但
   **MT7996 固件下载/初始化超时死循环**（`Timeout for initializing firmware` 反复），WiFi 全挂。
   特征：`wfo_state_flags=0x21`（正常=0x01）、compat 报 `irqs 38..43`（晚加载时=37..45）、
   IRQ 38/39 被 `mt76-npu.*` 与 WFO compat 同窗争用。
   结论：**WFO 唤醒与 MT7996 固件下载不能并发**。
2. **WiFi host 起来后手动 modprobe + PCI unbind/bind reprobe（r43 手工）→ 短暂成功假象**。
   reprobe 后 `NPU version: 0.1119`、5 SSID 恢复，但 ~200s 后 `Message 00120012 (seq 13) timeout`
   + `mt76_mcu_get_response` 卡死 → rpcd/hostapd/netifd/bridger 全部 D 态堆在 rtnl_lock。
   伴生 WARN：`mt7996e_hif can't enable MSI-X (MSI already enabled)`（combo 卡 hif 函数 rebind
   不复位）。**手工 reprobe 会僵尸化 mt7996 MCU，禁止再用**。
3. **r45 晚加载（现状）**：WiFi host 稳定，NPU 控制面在线，但 mt76 的 `mt76_npu_init()` 只在
   probe 时解析一次 `airoha_npu_get()`（无 lazy attach），晚到的 compat backend 不会被重扫 →
   数据面保持 host 路径，稳定可交付。

数据面攻坚归属 `docs/crysister-wfo-issue.md` Blocker2（MIB16 握手/PCIe 环地址视图）延伸：
下一刀在 mt76 侧——要么给 `mt76_npu_init` 加 station-add 时机的 lazy attach，要么解决
MT7996 固件 NPU 模式首下载与 WFO bringup 的时序协商（从 `wfo_state_flags=0x21` 与
`irqs 38..43` 两个差分入手）。

## 刷写方法（教训固化）

- **手动 `ubiupdatevol /dev/ubi0_0` 必然 RC=255（EBUSY）**：root 经 `root=/dev/fit0`→
  ubiblock0_0→ubi0_0 持有该卷，`ubi_update_start` 见 user_count≠1 直接拒。
- 正道 = **`sysupgrade <itb>`**：stage2 切 ramfs 释放 root → `fit_do_upgrade`(fitblk)→
  `nand_upgrade_fit` 重建 fit 卷，并自动保配置。流程：wget → `sha256sum` 比对 →
  `sysupgrade -T`（dry-run）→ `sysupgrade`。
- 镜像在制机上的验证链：从 itb 里 `hsqs` 偏移抠 squashfs → `unsquashfs4 -l ... etc/modules.d`
  确自加载条目在位、顺序正确，再发布。
- ⚠️ 警告：clean-room 驱动直接 ioremap NPU SRAM 与 mainline 驱动无互斥——**绝不允许在
  `&npu status=okay` 的 DTB 上加载 `airoha_npu_clean`**（r36 开机 panic 根因）。

## 版本谱系（fit 卷，同尺寸是 pad-to 128k）

| 版本 | sha256 前缀 | 内容 |
|---|---|---|
| r42-recovery | `89805aed` | 官方栈定版（回滚锚点，在 Mac /tmp/www） |
| r43-cleanroom | `ba2b84d9` | DTB 翻转首刷（无自加载，控制面靠手动 modprobe） |
| r44-cleanroom-auto | `a0f24197` | AUTOLOAD 45/55 实验 → **WiFi 固件时序雷，已回退** |
| r45-cleanroom-late | `ede8b8e8` | **设备在役**：AUTOLOAD 90/91，全自动，WiFi 无扰 |
| r46-cleanroom-macfix | `480802e1` | r45 + hotplug 99-airoha-factory-mac 进镜像（base-files ipk 需全量 make 才会重打包，`make target/install` 不够），下次升级窗口刷 |

踩坑补记：`target/linux/*/base-files/` 的覆盖文件是被 **base-files ipk** 打包的；只 cp 进
仓库目录不够，必须让 `make`（全量，非仅 target/install）重打 ipk，刷写前用
`unsquashfs4 -l <squashfs> etc/hotplug.d` 在镜像层验证，别只看仓库。
