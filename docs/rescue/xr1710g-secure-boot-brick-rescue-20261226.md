# XR1710G 安全启动变砖救援全记录（2026-12-26，实战成功）

> 结论先行：**救回来了，系统正常启动。** 全程只用 TTL 串口 + 自己 11/14 的 mtd 备份，
> 没有上编程器、没有碰 UBI（校准数据/配置毫发无伤）。
> 本文 = 事故报告 + 可复用的救援手册 + 全套脚本。

## TL;DR 三步

1. **门 A**（BootROM `Press x`）：XMODEM 递自家的 126K FIP → 启动链在 RAM 里跑起来（证明链本身没坏，只是 flash 里的烂了）
2. **门 B**（RAM BL2 `Press x to update firmware`）：XMODEM 递 mtd0 头 **512KB** → BL2 把它写回 **flash @0x0** → 冷启动复活到 `ECNT>`（原厂 U-Boot）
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

**根因**：`-F` 跳过了兼容性校验，刷机过程破坏了 flash **0x0–0x80000**（mtd0 前 512KB：
2KB preloader + 厂签 FIP 启动链）。BL2 自己还能跑（所以有 DRAM log 和报错），但它要
load 的 image id 3（BL33/U-Boot 一侧）在 FIP 里找不到了 → `-80`。
UBI 里的内核/rootfs **其实完好**——这次纯粹的只有启动链被毁。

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
- **门 B `Press x to update firmware`**（RAM 里的 BL2 才会打）：XMODEM 收的文件
  **写到 NAND flash 偏移 0**，NAND 机型期望 **完整前 512KB**（2KB preloader + FIP）。
- 两扇门是**接力**关系：门 A 让 BL2 在 RAM 里活过来 → 暖重启（不断电！）→ 门 B 才有机会
  把 512K 写回 flash。断电 = RAM BL2 蒸发 = 只剩门 A。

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
`Press x to update firmware` → 递 `mtd0-head512k.bin` → 写 flash@0。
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

---
*实战：2026-12-26 21:00–23:47 (+08)，设备 Gemtek XR1710G（AN7581GT, secure boot FUSED），
救援成功，UBI/校准零接触。关键情报来源：OpenWrt 论坛 W1700K 帖 #565（Rondom）。*
