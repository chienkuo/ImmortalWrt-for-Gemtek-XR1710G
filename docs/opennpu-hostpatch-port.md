# crysister host-patches 移植评估（OpenNPU / standalone PPE / WFO bus）

来源：
- `crysister/airoha-758x-packages` → `host-patches/immortalwrt-6.18/`（49 个）与 `host-patches/0001..0008`（8 个精简版）
- `crysister/airoha-758x-immortalwrt` → `target/linux/airoha/patches-6.18/`（234 个，含上述 host patches）
- `crysister/airoha-758x-wfo`（WFO firewall 插件 + host kmod）
- 目标：把 standalone PPE（991/995）、soc-bus（973/974/990）、WFO bus stub（999）等搬到本树。

## 两个 fork 的差异（2026-12-22）

| | 数量 |
|---|---:|
| 我们 `patches-6.18` | 271 |
| crysister `patches-6.18` | 234 |
| 同名同内容 | 163 |
| 同名不同内容 | 5 |
| 仅我们有 | 103（pwrt 28、DictXiong、YYH、XR1710G 专属、PON 等） |
| 仅他们有 | 66（960–969 netfilter、970–999 host 系列、若干更新 backport） |

49 个 host-patches 顺序打到本树（6.18.66 + 我们 270 补丁）上：
- 8 个已等效（reverse 检测，视为已在树中）：971 978 983 984 985 986-03 988 992
- 8 个能直接打上：974 975 977 986-01 999-wfo-bus-stub 999-zzh 999-zzi 999-zzj
- 33 个冲突（context 漂移/语义冲突）：970 972 973 976 979 980 981 982-01 982-02 986-02 986-06 986-07 989 990 991 993 994 995 997 998-01 998 999-z 999-zz 999-zza 999-zzb 999-zzc 999-zze 999-zzf 999-zzg 999-zzk 999-zzl 999-zzm 999-zzn

冲突主因：我们的 `airoha_ppe.c` / `airoha_eth.c` 已分叉（entry_prepare 在 696 行 vs 他们 386 行；多了 DictXiong 的 bridge-subflow 逻辑、pwrt 的 v14/v15 逻辑）。

## crysister 的设计要点

XG2010G（standalone 样板）DTS：
- 主 `&npu` → `status = "disabled"`；另建 `npu_clean: npu@1e800000`（compatible `airoha,an7581-npu`，reg 0x1e800000 0x78000，只匹配 `airoha_npu_clean.ko`）;
- `eth` / `wifi` 节点去掉 `airoha,npu = <&npu>` → `airoha_ppe_npu_expected(eth)` = false → `ppe->standalone = true`;
- `airoha_ppe_init` 里直接 `airoha_ppe_hw_init()`；`airoha_ppe_setup_tc_block_cb` 跳过 `airoha_ppe_offload_setup()`（不找 NPU）；
- NPU 归 `kmod-airoha-npu`（clean 驱动）+ OpenNPU 固件（`airoha-npu-firmware`）管；
- `ppe_ext` / `ifc_qos` 平台节点给对应的 kmod。
- 他们的 XR1710G DTS 仍走 in-tree NPU（`status="okay"` + phandle，standalone=false）。

## 995 里对 bound=0 的线索

- "Leaving the bind limits at 0 prevents the PPE from learning any UNBIND/BIND entries" —— 本树 `airoha_ppe_hw_init` 确实写了 BIND_LIMIT0/1（0x3fff3fff / 0x3fff0001）、UNBIND_AGE、TB_CFG aging/scan，暂不适用。
- standalone 把 `UNBIND_AGE` 的 MIN_PACKETS 从 1000 改成 30；`PPE_FLOW_CFG_L2_BRIDGE_MASK` (BIT15) 保持 0（我们 0x73c0 是 0）；bridge 5T 清 BIND_TTL（我们 9999-74 已有）。
- PPE2 SRAM 的 `REG_PPE_RAM_CTRL(1)` 索引要减 `PPE_SRAM_NUM_ENTRIES`；`airoha_ppe_flush_sram_entries()` 错误传播；GDM3/GDM4 WAN 角色（xpon 板）。
- 另外我们的 bridge-subflow 路径有 `if (!rcu_access_pointer(ppe->eth->npu) || …) goto unlock;` 守卫（9999-46/47 引入），standalone 下 eth->npu=NULL 会直接跳过 bind 提升 → 移植 standalone 时必须一起改。

## 计划

1. `airoha_soc_bus` 基础设施 + standalone PPE（991 的 standalone 部分，去掉 xpon 依赖）+ 995 的 standalone 修复。
2. 加 feed 包：`airoha-soc-specs`、`airoha-npu-firmware`、`kmod-airoha-npu`(clean 驱动)（+ ppe-ext/ifc-qos 视需要）与 `airoha-758x-wfo` 的 kernel 部分。
3. XR1710G DTS 改成 crysister 式：disable 主 npu、加 npu_clean 节点、去掉 eth/wifi 的 airoha,npu phandle（→ standalone），ff。config 选中 clean 驱动/firmware 包。
4. 构建、刷机、看 standalone PPE 下 `ppe/bind` 是否 >0（bound=0 的关键验证）。
5. 补 WFO bus stub 与其余 host patches（逐条）。
