# XR1710G 安全启动变砖救援全记录（2026-12-26，实战成功）

> 结论先行：**救回来了，系统正常启动。** 全程只用 TTL 串口 + 自己 11/14 的 mtd 备份，
> 没有上编程器、没有碰 UBI（校准数据/配置毫发无伤）。
> 本文 = 事故报告 + 可复用的救援手册 + 全套脚本。

## TL;DR 三步

1. **门 A**（BootROM `Press x`）：XMODEM 递自家的 126K FIP → 启动链在 RAM 里跑起来（证明链本身没坏，只是 flash 里的烂了）
2. **门 B**（RAM BL2 `Press x to update firmware`）：XMODEM 递 mtd0 头 **512KB** → BL2 以它为启动源继续引导 → RAM 里的 `ECNT>`（原厂 U-Boot）
3. **U-Boot `loadx`**（串口 XMODEM）：把备份的 mtd3（chainloader）/ mtd1（uenv）灌进 RAM 再 `flash write` 回各自分区 → reset → **正常启动**

前提只有一个：**你手上必须有变砖前的 mtd0/mtd1/mtd3 备份**（见 §7 备份方法）。
没有备份，本文的路在 §5「 fused 墙」处就是死路。

---

## 1. 事故时间线

| 时间 | 事件 |
|---|---|
| 12-26 白天 | `sysupgrade -F` 强刷自编译 rebuild11（upstream merge 产物 `7344a3d5…`，已 revert 为 `f6a89450a2f`） |
| 刷机后 | 无限重启：`Secure key exist` → DRAM log → `ERROR: BL2: Failed to load image id 3 (-80)` → `Press x to load BL31 + U-Boot FIP` → `C` → 死循环 |
| 12-26 深夜 | TTL 串口救援：门 A → 门 B → loadx，**修复完成，正常启动** |
| 12-26 深夜–12-27 凌晨 | **复发 ×3**：每次启动进 rebuild11 系统后 `BL2: -80` 再现、mtd3 头变 `UBI#`；验尸锁定真根因（见下） |
| 12-27 01:05 | 下划线 DTS 重建正确布局镜像 `XR1710G-GOOD-ubi700000.itb`（sha256 `e0051745…`），http_recovery 刷入后以 vendor 四分区布局启动，**终局** |

**根因（终版；最初"刷机毁掉前 512KB"的诊断只对了一半）**：连字符 DTS
`an7581-gemtek-xr1710g-ubi.dts` 把 **`ubi@0x20000`–闪卡末端的 511MiB**（配合
`ubi.fm_autoconvert=1`）写成了 UBI 的地契——而原厂启动链的 **FIP 尾巴（idx7/idx8 镜像，
延伸到约 `0x53353`）恰好越过了 0x20000 这条保护线**。该系统每次启动：UBI attach 把无
UBI 头的 PEB 当陌生块收编 → 磨损均衡/卷写入认领 → **格式化 FIP 尾巴**。启动一次吃一口，
几次之后链彻底死掉——完美解释"一启动进 Linux 就砖、纯 U-Boot 怎么折腾都没事"。
修复 = `target/linux/airoha/image/an7581.mk` 的 `DEVICE_DTS` 换成下划线版
`an7581-gemtek_xr1710g-ubi`（vendor@0–0x600000 整段只读 + chainloader@0x600000 +
ubi@0x700000 + reserved_bmt@0x1be00000，与 chainloader/vendor U-Boot 的地界完全咬合）。
**rebuild11 血统（含 `XR1710G-RECOVERY-USE-THIS-30652d43.itb`——内核 dtb 里
`partition@20000`×9）是毒家族，其"每次启动重写分区"的指控属实，禁用。**

## 2. 启动链与分区地图（AN7581GT，512MB SPI-NAND，BMT 固件管理）

| 偏移 | 分区 | 内容 |
|---|---|---|
| `0x000000` | mtd0 (2MB) | 2KB preloader + FWK TOC@`0x800`（magic `AA640001`）+ 9 个镜像：BL2、6 个 DRAM blob、idx7、**idx8=LZMA 原厂 U-Boot**（解压 488KB，含 `ECNT>`、`flash imgread`） |
| `0x200000` | mtd1 (2MB) | uenv（U-Boot 环境；坏了就 `bad CRC, using default environment`） |
| `0x400000` | mtd2 (2MB) | admin env |
| `0x600000` | mtd3 (1MB) | chainloader（`boot_ubi` / http_recovery `192.168.0.1`） |
| `0x700000`+ | UBI | ubootenv / fit / rootfs / **factory 校准（孤本，绝对不能碰）** |
| 尾部 | reserved_bmt | BMT 坏块表，原厂 bootloader 依赖 |

启动顺序：**BootROM**（验 efuse 签名，找 flash FIP / 串口 xmodem）→ **BL2**（DRAM init，
可收 BL31+BL33 FIP）→ BL31/BL33（= 原厂 U-Boot `ECNT>`）→ chainloader → OpenWrt。

## 3. 两扇门（本局最关键的情报）

权威出处（同 SoC 家族 Gemtek W1700K，Rondom 2025-11-01）：
<https://forum.openwrt.org/t/quantum-fiber-w1700k-support/222776/565>

- **门 A `Press x to load BL31 + U-Boot FIP`**（砖态链 / BootROM 都会打）：XMODEM 收 FIP，
  **装载进 RAM 直接执行**。NAND 机型要求 TOC 起始、≤ ~126KB（`0x1F800`，正好等于
  TF-A 源码里 BL1 阶段的 `FIP_MAX_SIZE`——我们的 126K 切片一次通过，互为印证）。
- **门 B `Press x to update firmware`**（RAM 里的 BL2 才会打）：XMODEM 收 **完整前 512KB**
  （2KB preloader + FIP）。**它的写入行为从未被证实**：两次上传后回读 flash 低区无变化
  （曾据此判它"不写 flash"），但若门 B 按裸物理寻址写、回读走 BMT 逻辑寻址，那读的根本
  不是同一块地，判决无法下达。**保守结论：永远不依赖它的写能力，只当接力启动器用**——
  BL2 从上传镜像里取 BL31/BL33 继续启动，落 `ECNT>`。
- 两扇门是**接力**关系：门 A 的 126K 切片只含 BL2（BL33 在 FIP 尾部，链已坏时取不到 →
  落门 B）→ 门 B 的 512K 头含完整链 → 启动进 RAM U-Boot。断电 = RAM BL2 蒸发 = 重新接力。

### ⚠️ fused 墙（为什么社区镜像在救砖时永远无效）

本机 efuse 有厂签 key（`Secure key exist`）。**串口 XMODEM 递进去的 BL2 同样要过 efuse
签名校验**——"serial recovery does not enable you to do more than you would be able to do
anyways"（同上论坛帖）。所以 Loong1996 / pbs05 / curtainyun 等社区 preloader/FIP 在这台
芯片上**永远不可能启动**，此前所有"递社区 FIP 无反应"的静默失败全部由此解释。
**能救 fused 板的只有这台板子自己 mtd0 里的厂签原件。** 备份 = 唯一生路。

## 4. 实战步骤（脚本都在本目录，用法 `python3 <脚本>`，依赖 pyserial）

### 准备

```sh
# 依赖
python3 -m venv venv && venv/bin/pip install pyserial

# 从 mtd0 备份切出两枚"钥匙"（README 的 126K=0x1F800 不是约数，是硬上限）
dd if=mtd0-backup.bin of=mtd0-fip126k.bin  bs=1 skip=2048   count=129024   # 门 A 用
dd if=mtd0-backup.bin of=mtd0-head512k.bin bs=1             count=524288   # 门 B 用
# 自检：head 文件偏移 0 是 ARM 指令头（00 f0 20 e3），偏移 0x800 是 TOC magic 01 00 64 aa
```

### 第一步：门 A + 门 B 连发 → 修复启动链

```sh
venv/bin/python door_session.py     # 或 final_session.py（后者到 ECNT> 后完全交权）
```

脚本自动：冷启动等 `Press x` → 递 `mtd0-fip126k.bin` → 设备暖重启 → 等
`Press x to update firmware` → 递 `mtd0-head512k.bin` → BL2 用它接力启动。
**写入范围只有 0x0–0x80000**，正是灾区；env/chainloader/UBI 全在射程外。

成功标志：冷启动出现 DRAM log → `Hit any key to stop autoboot` → `ECNT>`
（此时 env 会报 `bad CRC, using default environment`——正常，第二步治它）。

### 第二步：U-Boot 串口灌分区 → 修 uenv + chainloader

TFTP 在 macOS 上踩了坑（见 §6），改用 U-Boot 自带 `loadx`（XMODEM，目标地址 =
`loadaddr=0x81800000`），全自动：

```sh
venv/bin/python serial_restore.py
# 只做两次：loadx→mtd3-backup.bin(1MiB)→erase/write @0x600000 0x100000
#           loadx→mtd1-backup.bin(2MiB)→erase/write @0x200000 0x200000
# 然后 printenv 复核、reset、转纯透传
```

手动等价命令（在 `ECNT>` 逐条敲）：

```
loadx                              # C 出现后主机端 sx --xmodem <文件> > /dev/cu.xxx
flash erase 0x600000 0x100000
flash write 0x600000 0x100000 0x81800000
loadx
flash erase 0x200000 0x200000
flash write 0x200000 0x200000 0x81800000
reset
```

### 第三步：验收

reset 后 env 无 bad CRC、`bootcmd` 指回 `0x600000` → chainloader → `boot_ubi` →
UBI 里 rebuild11 内核 + rootfs（从未被破坏）→ **正常启动**。✅（本次实战止于此，
连 chainloader 的 http_recovery + recovery.itb 都用不上。）

## 5. 脚本清单（本目录）

| 脚本 | 用途 |
|---|---|
| `door_session.py` | **主武器**：门 A→门 B 全自动连发，状态机按 `ress`/`irmware` 区分两扇门 |
| `final_session.py` | 同上的变体：见到 `ECNT>` 后永久关闭自动按键，纯手工（怕脚本抢键就用它） |
| `serial_restore.py` | 第二步全自动：U-Boot `loadx` 收 XMODEM + `flash erase/write`，1K 块失败自动降 128B |
| `rescue_session.py` | 侦察期主力：phase1 抢 `Press x` 自动发送，phase2 交互 + 按键弹幕 |
| `xr_send_fip.py` | 单发 XMODEM（在任意 `C` 提示上递一个文件） |
| `serconsole.py` | 115200 纯透传终端 |

端口硬编码 `/dev/cu.wchusbserial2120`，换线换口改 `PORT` 即可。

## 6. 踩坑簿（每条都是真金白银的时间）

1. **fused 墙**：一切社区镜像在 `Secure key exist` 板上无效，别再试（§3）。
2. **门 B 只活在暖重启之后**：断电 = RAM BL2 蒸发；先门 A 后门 B，顺序不可颠倒。
3. **com.apple.tftpd 装死**：U-Boot 的 RRQ 带 `blksize 1468 / timeout 5` 选项时，Mac 的
   tftpd 对 localhost 应答正常、对路由器方向**收包不回包**（tcpdump 实锤）。用 `loadx`
   串口路线 5 分钟解决，别和它纠缠；或换 dnsmasq/tftpd64 类服务器。
4. **按键弹幕会污染 U-Boot 输入**（命令粘连、`<INTERRUPT>` 刷屏）：进了 `ECNT>` 就立刻
   停掉一切自动按键（`final_session.py` 的设计初衷）。
5. **U-Boot xmodem 对 1K 块支持不稳**（AXON 1.6 = 2014.04 魔改），`serial_restore.py`
   内置 1K→128B 自动降级。
6. `flash er1800000` 这种粘连只会打 usage，不会误写——但别赌，逐条看清回显。
7. **UBI 的 factory 卷是射频校准孤本**；本次全程 0x700000 以上一个字节没动。

## 7. 备份纪律（这次的救命恩人怎么来的）

2026-11-14 在 OpenWrt 运行态做的 sha256 验证备份（`~/Desktop/xr1710g-boot-backup-20261114/`）：

```sh
# 在路由器上（mtd 号按 /proc/mtd 对应：0=vendor boot, 1=uenv, 2=admin env, 3=chainloader）
cat /dev/mtd0 > /tmp/mtd0.bin; sha256sum /tmp/mtd0.bin   # 再 tftp/scp 拉回电脑，二次校验
```

**任何刷机实验之前，先确认这四片备份在电脑上是新鲜且校验通过的。** 本次 mtd0 头 512K
与 mtd1/mtd3 三份文件即全部救援物资。

## 8. 预防

- `sysupgrade -F` 是"跳过一切兼容校验"的意思——对**自己刚编译的、布局可疑的**镜像尤其危险。
  升级前先想：这个镜像会往 0x0–0x700000 写什么？
- 本 target（`gemtek_xr1710g-ubi`）正常路径只写 UBI 卷；本次是 rebuild11 的特殊内容
  殃及了 vendor 区。**不要给 sysupgrade 镜像往 MULTI_BOOT/vendor 区塞东西**。
- 常备：TTL 串口线 + 本目录脚本 + 四片 mtd 备份 +（可选）一份能用的 recovery.itb。

## 9. 遗留事项

- 容器 `/work/repo` 与主机 `f6a89450a2f`（revert）同步后再做任何重编译。
- `ASK-UPSTREAM.md`（社区求助稿）里"求社区 mini-FIP"一段已被 fused 墙结论作废，
  如仍要发帖，改写为 fused 板救援经验交流。

## 10. 终局（12-26 深夜 → 12-27 凌晨）：复发-验尸-根治全记录

### 复发-验尸-根治时间线
| 时间 | 事件 |
|---|---|
| 00:02 | 门 A+门 B 两连 → ECNT> 写入 mtd1/mtd3，回读全对 |
| 00:4x | 让 rebuild11 系统再启动了一次 → 下次上电 mtd3 头部 = `UBI#`（`55 42 49 23`，UBI 擦头，凶手签名），mtd0 又 `-80` |
| 00:5x | 拆 `USE-THIS` 的 FIT：内核 dtb `partition@20000`×9、无 `0x700000` —— 与容器 Dec 26 09:54 构建产物字节同大小，毒家族确认 |
| 01:05 | 容器内切 `DEVICE_DTS` 下划线重编 → 拆箱验尸（无 bl2/@20000/fip，四分区+nvmem 齐）→ `XR1710G-GOOD-ubi700000.itb` |
| 01:1x | `reflash_now.py`（ECNT> 直连版：loadx→erase→write→回读）重写 mtd0–3 全家 |
| 01:3x | 上电狂敲回车截住毒系统 autoboot → `flash read 0x600000`+`md.b` 验 `27 05 19 56` → `bootm`+抢键进 chainloader → `http_recovery` → 上传 GOOD |
| 01:4x | 新系统起来：`/proc/mtd` = **vendor/chainloader/ubi@0x700000/reserved_bmt**，fit 卷 Data bytes=88691835=GOOD 文件大小，循环终结 |

### factory 校准卷不是孤本——可从 mtd2 备份重建（重要资产结论）
射频校准与 MAC 的**源头在 0x400000–0x600000 的 DSD 分区**（= 本地 mtd2 备份，11-14 版，
sha256 已验）：文本区含 `wan_mac/lan_mac/serial_number/fan_id/wifi_ssid/wifi_passphrase…`，
RF EEPROM（`0x7990` 魔数 + 约 2KB 校准表）在 **+0x5000**。
`system` UBI 被重新格式化（http_recovery 重建卷，factory 卷 data_bytes=0）≠ 校准丢失。
下划线布局 factory 卷的卷内布局（`an7581-gemtek-common.dtsi`）：
`eeprom@0x0`（0x1e00）、`wan_mac@0x5000`（二进制 6B）、`lan_mac@0x6000`（二进制 6B，mac-base）。
重建配方（在 Mac 上构造 64KiB 卷镜像）：

```python
out = bytearray(0x10000)
out[0x0000:0x1e00] = mtd2[0x5000:0x6e00]                      # EEPROM
out[0x5000:0x5006] = 文本 wan_mac 转二进制（00:58:28:D7:3D:17 → bytes）
out[0x6000:0x6006] = 文本 lan_mac 转二进制（…:18）
# scp 到设备后：ubiupdatevol /dev/ubi0_3 /tmp/factory_vol.bin && reboot
```

### 教训重申
- **门 B 不可信写入，只可接力**（§3 已改）。
- **BMT 逻辑寻址 vs Linux 物理 mtd 视图是两套地址空间**：0x20000 布局让 Linux 用
  自己的地图合法蚕食 BMT 侧的启动链地契，回读验证与破坏可以互不可见。
- **写后必须掉电回读**才许发"修复完成"——当夜最后一次没做就宣布，立刻被 UBI# 打脸。
- **bananaguard**：ImmortalWrt 自带 ssh 封禁；强杀 expect 会话造成的连续半开会话会吃 BAN
  （连 password banner 都不发）。远程救援要一次性脚本，别反复敲门。

---
*实战：2026-12-26 21:00 → 2026-12-27 02:00 (+08)，设备 Gemtek XR1710G（AN7581GT,
secure boot FUSED）。终态：正确布局 ImmortalWrt 运行中，校准源完好可重建 factory 卷。
关键情报来源：OpenWrt 论坛 W1700K 帖 #565（Rondom）、openwrt/openwrt#22397、
akorshun/xr1710g-backup-and-flash。*
