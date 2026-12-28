# r23 任务书 — WFO 环区迁 DRAM（blocker② 歼灭战）

日期：2026-12-28 10:30 ｜ 分支：`exp/official-npu`（基线 2300f7af549，含 blocker① 修复 5d4ce12b287）
设备现状：AP 模式定版（txpower 14dBm、dhcp ignore、host 模式 NPU 模块在 /root/wfo-off/）

## 一、目标

r23 固件让 NPU 复活：MT7996 WFDMA 环、TXD_FAST、TX_BUFID_RING 全部放进 **PCIe 可达的 DRAM**
（DTS `npu_wfo_main@90e0e000` 512K），消灭"首包 RX 后 AER CmpltTO → 78s WM MCU 死"。
验收 = soak ≥2h 零 AER/零 SER + 空口吞吐走 offload + 用户无需再关 NPU。

## 二、根因回顾（已硅验证，勿再调查）

- WFO 把 `main_base` 放在 NPU main SRAM 尾部，`wfo_sram_phys()` 用 `npu_sram_to_dma_phys = va & 0x1FFFFFFF`
  报 SRAM 别名地址给芯片；MT7996 WFDMA 是 **PCIe bus master**，PCIe inbound 不映射 NPU SRAM
  → 环取包永不完成 → AER Completion Timeout → WM MCU 挂。
- 证据链：r21/r22 首包 RX 后固定时间死亡；`WLAN_GET_RXDESC_BASE` RPC 返回值即芯片写入
  WFDMA 基址寄存器的 PA（backend_mt7996_ctrl.c:65-95）——它就是那个 SRAM 别名。
- **范围确认**（今天核实）：main 区（WFO_MAIN_TOTAL 0x68000）含 4 组 WFDMA 环 + IND_CMD +
  MSDU_PG + TXD_FAST(64K+128K) + TX_BUFID_RING + TXD_SLOW —— 全部被芯片 DMA 触及，
  **整区搬家一次修完**。L2C 环（FE TDMA，SoC 内部 master）不用搬。

## 三、设计（MIB16 握手协议）

```
DTS "wfo-main" ──(probe 解析)──> kmod iowrite32(MIB16=PA) ──(先于 hart0 释放)──>
FW boot_init npu_mmio 读 MIB16 ─┬─ ≠0 → main_base=wfo_dram_uncached(PA)，main_dram_pa=PA
                                └─ =0 → 老 SRAM 布局（向后兼容，fail-closed）
此后 wfo_sram_phys(va) 对 [main_base, +0x68000) 返回 main_dram_pa+off（真 DRAM PA），
其余地址走老 SRAM 别名。host 侧经 WLAN_GET_RXDESC_BASE 拿到的即真 PA，自动一致。
```

- PA 全程 = CPU PA = 芯片 PCIe 视角 PA（host 路径 npu_dma@84a00000 环已实证恒等）。
- MIB16 空闲（8/10/11/12/13/19/21 已占，grep 实证）；`of_reserved_mem_region_to_resource_byname`
  是 wfo_compat.c:98 现成 API；`npu_map_pages` 只读 memory-region[0]，列表加长无副作用（已核实）。

## 四、改动清单（6 文件）

| # | 文件 | 改动 | 验收 |
|---|---|---|---|
| 1 | `airoha-soc-specs/include/airoha_npu_mbox.h` | +`AIROHA_NPU_MIB_WFO_MAIN 16U` | 宏存在 |
| 2 | `kmod-airoha-npu/src/airoha_npu.c` | probe 中 MIB12 旁：解析 "wfo-main" → MIB16；dev_info 打印 PA | dmesg 见 `wfo-main ring PA 0x90e0e000` |
| 3 | `target/linux/airoha/dts/an7581-gemtek_xr1710g-ubi.dts` | npu_clean memory-region +`<&npu_wfo_main>`、names +`"wfo-main"`（节点本体已在 npu-wlan.dtsi wip，链 common→mt7996.dtsi→wlan.dtsi 已通） | dtb 里 phandle 可解析；boot dmesg reserved mem 见 npu-wfo-main 512K |
| 4 | `airoha-758x-wfo/include/mt7996_wfo_hw.h` | ctx +`main_dram_pa`；`wfo_sram_phys` DRAM 窗分支；COMPAT 1111→**1112** | 编译过 + debugfs `wfo_compat_ver=1112` |
| 5 | `airoha-758x-wfo/firmware/backend_mt7996_ctrl.c` | boot_init 读 MIB16 分支（DRAM 优先，SRAM 兜底），日志含模式+PA | FW log `Main=... DRAM PA=0x90e0e000` |
| 6 | PKG_RELEASE：npu-firmware 10→**11**、kmod-airoha-npu 1→**2**、wfo 1→**2** | 触发重建 | ipk 版本号 |

## 五、部署要点（关键陷阱）

- **npu_enable**：99975 默认值现已还原 false（2300f7af549）。r23 要 NPU 干活必须 `mt76 npu_enable=1`：
  镜像内落 `/etc/modules.d/64-mt76` = `mt76 npu_enable=1`（kmod-airoha-npu conffile 或 base-files）。
  ⚠️ 用户设备上 overlay 里那份是 `npu_enable=0`，刷机说明必须写：保留配置升级时删/改它。
- 模块归位：r23 镜像自带 45-airoha-npu/55-airoha-wfo/65-mt7996e autoload（99cf8c60ac6），
  recovery 全新刷则天然归位；/root/wfo-off 只存在于当前 overlay。
- 构建顺序：容器 `xrbuild` 先 `package/airoha-opennpu/{airoha-soc-specs,airoha-npu-firmware,airoha-dataplane-core/kmod-airoha-npu,airoha-758x-wfo}` 单包编译过语法，
  再全量 itb；导出 /tmp/www 更新 sha256 + 刷机说明。
- 深检三步（r22 流程）：itb 里验 FW blob 内嵌、dtb 里验 wfo-main 节点、模块 npu_enable 行。

## 六、验收清单（刷后）

1. dmesg：`wfo-main ring PA 0x90e0e000`、无 AER、无 `cannot find device node npu`
2. debugfs/status：`wfo_compat_ver=1112`、harts 全 ready、`iw dev` 5 SSID
3. mt76 侧：NPU 分支激活（npu_enable=Y + provider 在场）、`tx failed` 增量≈0
4. soak ≥2h：`/tmp/soak.log` 零 AER/零 SER/零 WM timeout（老 bug 78s 必死，2h 是硬指标）
5. 用户手机复测：拿 215.x 地址 + 实测吞吐（offload 计数涨）

## 七、风险与回滚

- DRAM 环增加 PCIe 往返延迟 → 吞吐可能低于 SRAM 理论值；可接受（活着 > 快）。
- 若 PCIe 对 0x90e0e000 段仍不可达（理论不该，npu_pkt 0x8a000000 同段已通）→ 把环挪进 npu_dma 池内再试（一行 DTS 地址）。
- 回滚 = 刷回 r22（sha d64f430f…bacc，/tmp/www 还在）；MIB16=0 兼容路径保证新 kmod 配旧 FW 也安全。
- 上游问句（crysister issue 附带）：AN7581 是否给 NPU SRAM 配了 PCIe 可见别名（iATU/GBPA）——有则未来一行转换替代搬家。
