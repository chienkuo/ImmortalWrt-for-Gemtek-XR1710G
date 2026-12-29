# 2026-12-27 WFO 通宵排查复盘（r16→r22 全版本死法 + 两个真凶 + 当前状态）

> 交付对象：机主本人。上游技术版见同目录 `crysister-wfo-issue.md`（英文）。

## 一句话总结

**两个互相独立的硬件级 bug 叠在一起**，伪装成"玄学概率病"了一整天：
1. **真凶①（已修，r22）**：TCN 协处理器状态挤爆 main SRAM，WFO 池初始化被静默拒绝 → `failed setting NPU wlan rx desc size`
2. **真凶②（待修，r23）**：给 MT7996 芯片的描述符环地址是芯片够不到的地址段 → 第一包 RX 流量后芯片 DMA 悬空（AER Completion Timeout）→ WM MCU 死亡

## 版本死法病理学表

| 版本 | 固件尺寸 | 死法 | 事后解释 |
|---|---|---|---|
| r12 | — | （兜底基线，已知良好）| TCN/SRAM 雷未埋 |
| r16/r18 | 50692 | probe 报 `desc size`，无 timeout 行 | 池空→SET_DESC 回 FAIL |
| r17/r19 | 50756 | 同上 | 同上（defer 只兜"基址缺失"没兜"池空"）|
| r20 | 50820 | 同上 | 同上 |
| r21 | 51460 | `wlan mbox timeout (ifindex 8)` + hart0 卡死 | SET_DESC 改永不 FAIL 后，host 首次走到 DESC(8)：ind_cmd 裸写 `main_base(=0)+0x10000` → 总线卡死 |
| **r22** | 51460 | **probe 全绿**，但 WiFi 起来 ~78s 后芯片死 | 真凶①修复生效；真凶②登场（AER CmpltTO）|
| r22+NPU关 | 51460 | **稳定（soak 29/29 全绿）** | 真凶②只在 WFO 在场时触发 |

## 真凶①细节（SRAM 预算）
- `g_tcn`（90.7KB，`.npu_sram_work`）+ WFO_MAIN 416K 布局 = `0x3e8850c0` > 上限 `0x3e878000`，超 52KB
- `boot_init` 拒绝初始化但不说话（FW UART 被 host 静音）→ 池全空 → 一切环填充失败
- 修复 `5d4ce12b287`：g_tcn 挪 DRAM .bss（纯软件状态零 DMA 依赖）+ ind_cmd 加 sram_ready 保险丝
- 铁证三件套：telemetry flags=0（devmem 实测）、ELF 符号算术、"白天健康其实是 TCN 引入前的旧构建"

## 真凶②细节（芯片 DMA 地址不可达）—— 你串口 AER 日志一枪钉死
```
[57s] 5 SSID 全活 → [78.6s] MCU 不回话 → [78.8s] AER CmpltTO ×7, Requester=14c3:6899(MT7996)
→ [81s+] Firmware is not ready for download 死亡循环 → hostapd D 状态 → 全灭
```
- `npu_sram_to_dma_phys() = va & 0x1FFFFFFF` 把环地址 `0x3e81d0c0` 变成 `0x1e81d0c0` 写给芯片
- 芯片 DMA 只被证明到得了 DRAM（纯 host 模式全屋流量 0 错）；SRAM 别名区不解码 → 请求悬空
- 上午报告里的"L1 SER 150-215s 饥饿论"其实是同一个事件的迟到版本（取决于第一包 RX 何时到）
- **r23 方案**：416K 环区整体迁 DRAM 保留内存节点（照 pkt/ba 同款下发），`main_base` 本来就是运行时变量，纯管道改动

## 路由器当前终态（已交付使用）
- **r22 镜像（sha `d64f430f…bacc`）+ NPU/WFO 模块休眠**（`/root/wfo-off/`）
- **AP 模式**：全口桥接(wan/lan2/lan3/lan4)、br-lan=`192.168.215.2/24`、网关/DNS=215.1、管理页 `http://192.168.215.2`
- **5 SSID 原版还原**：Akuo105(2.4G)、Akuo105(5G ch36)、Akuo105-6G(ch37)、Akuo105_Wi-Fi5、Akuo1052，密码 `Zhangjianguo@105`
- **DHCP 在 XR 上**（实测你上游不发包——新设备必须靠它）
- 30min soak：**29/29 全绿**（5 SSID 全程在、5 台你的设备自动回连、SER=0、固件超时=0、beacon 0 丢、内存无泄漏）

## 随时可用的回滚/归位命令（SSH `root@192.168.215.2`）
```
# NPU/WFO 归位（等 r23 或想复现死亡时）
mv /root/wfo-off/* /etc/modules.d/ && reboot
# 再次休眠
mv /etc/modules.d/45-airoha-npu /etc/modules.d/55-airoha-wfo /root/wfo-off/ && reboot
```

## 诚实记账
- **recovery 刷机把 overlay 配置抹了**（今晚已重建 network+wireless）。备份 `backup-ImmortalWrt-2026-11-11.tar` 里的**其他服务配置（adguard/3proxy/lucky/dawn 等）没有恢复**——当前镜像里没装的装了也要另配，需要的话下次专攻
- Mac 侧临时配置已还原（en1 DHCP、WiFi 关闭回原状）；早先 en0 上试过的 `192.168.99.1` 若还在需要你跑一次 `sudo ifconfig en0 -alias 192.168.99.1`
- 刷机包 HTTP 源 `192.168.215.174:8000` 还开着（r23 要用），不用了说一声我关掉

## r23 待办（下次会话开工）
1. DTS 加 `wfo-main: memory@… { size=<416K> }` 保留区 + compat 用 `of_reserved_mem_region_to_resource_by_name("wfo-main")` 下发
2. 固件 `boot_init`：main_base 等 host 下发（新 SET 命令或复用 init_memory 序），SRAM 尾部布局表退役
3. 语法检查→PKG_RELEASE=11→构建→导出→深检三步→你 recovery 刷→soak+空口实测
4. 问 crysister：AN7581 有没有给 NPU SRAM 配 PCIe 可见别名（iATU/GBPA）——有就一行转换替代搬家

---

## 追加破案（28 日 00:40–01:15）：WiFi "获得不到地址" 的**真凶是发射功率**

### 症状
纯 host 模式（NPU 已休眠）下，AP 广播正常、手机能关联（WPA 四次握手完成）、
但**拿不到 DHCP 地址**；有线口正常。用户判断"关 DHCP 后应由网关 215.1 分配"方向正确，
XR 本机 dhcp.lan.ignore=1 保留。

### 破案链（每步都有帧/计数为证）
1. **上游 DHCP 正常**：用 `udhcpc` 探针走 br-lan 广播，215.1 秒回 OFFER（.247），DORA 完整 → 网关没问题
2. **桥转发正常**：双层抓包证实手机 DISCOVER 出桥（`0.0.0.0.68→255.255.255.255.67`）、网关 OFFER 已单播回桥
   （`192.168.215.1.67→192.168.215.212.68`）、帧已送达 `phy1.0-ap1` 无线口
3. **死在空口 AP→STA 下行单播**：`iw station dump` 显示关联客户端 `tx failed≈tx attempts`
   （手机 56/56、5G 客户端 1288/1380），EAPOL 小包能过、DHCP 单播全灭 → 低速信标存活、OFDM 数据帧收端 FCS 校验失败不 ACK

### 真凶：`wireless` 里 `txpower '28'/'30'`（dBm）
原厂/备份配置把发射功率写成 28/30，OpenWrt 按 **dBm** 解析 → 2.4G 28dBm、5/6G 30dBm 让 PA 进入饱和/失真区，
OFDM 数据帧 EVM 崩坏 → 收端丢弃不 ACK → `tx failed` 全灭。低速 BPSK（信标/EAPOL）鲁棒性强所以"看着能连"。

**修复**：三 radio `txpower` 一律降到 `'14'` dBm（uci 写入并 commit，重启不丢）：
```
uci set wireless.radio0.txpower='14'; uci set wireless.radio1.txpower='14'; uci set wireless.radio2.txpower='14'
uci commit wireless; wifi
```
**验证（Mac 直连 Akuo105 实测）**：秒拿网关地址 215.212、ping AP 60 包 0% 丢、ping 223.5.5.5 30 包 0% 丢（默认路由走 en1 空口全程）、
`tx failed` 增量转负/归零、DHCP 无重发（全网无卡住客户端）。

### 一个被排除的错误假设（诚实记账）
中途我怀疑过 mt76 `npu_enable` 默认值被 r13-expt 从 false 反成 true（补丁 99975），理由是"NPU 缺席仍走 NPU 分支屏蔽 WM 环中断"。
已把补丁默认值改回 false 并提交 `2300f7af549`（PKG_RELEASE=11），设备侧也加了 `/etc/modules.d/64-mt76` 传 `npu_enable=0`。
**但冷启动后 `param=N` 空口失败依旧** → npu_enable 不是本次"拿不到地址"的原因，真凶是 txpower。
该提交仍是正确的（r13-expt 那个"do not merge"默认值翻转本就该还原），只是与 DHCP 故障无因果。

### 当前定版形态（AP 模式）
- br-lan 静态 192.168.215.2/24、wan/lan2/lan3/lan4 全桥进 br-lan、网关 215.1、DNS 223.5.5.5+119.29.29.29
- XR 本机 DHCP 关闭（dhcp.lan.ignore=1），地址统一由上游网关 215.1 发放
- 三 radio txpower=14dBm；5 SSID；纯 host 模式（NPU 模块在 /root/wfo-off/）
- 待手机复测拿地址即定版；r23（NPU 复活）另议，与本问题无关

---

## 后记 2026-12-28：r23 之后的"另议"已经落地——官方 NPU 栈首次端到端跑通（r42）
r35（DTS 放行 mainline npu）→ r36（拆 clean-room AUTOLOAD 空壳）→ r38（WRDM 环缓冲区改裸 PA，mt76 补丁 99985）→ r42（TX 环缓冲按 WFDMA 契约带内 TXD，补丁 99986）。
验收：5 SSID、12 台终端自动重连、15 小时零 CmpltTO/零 SER/零 WARN、HE-MCS8/VHT-MCS9 实速率。全程取证与教训见 `2026-12-28-official-npu-silicon-bringup.md`。
