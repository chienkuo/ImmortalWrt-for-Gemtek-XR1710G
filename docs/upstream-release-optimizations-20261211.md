# 上游 release 页面更新审计（naoki66，2026-12-06 版）

上游仓库 `naoki66/ImmortalWrt-for-Gemtek-brightspeed` 的 release 页面在
2026-11-12 至 2026-12-06 期间连续发布了 6 个版本（20261112 / 20261115 /
20261120 / 20261121 / 20261125 / 20261127 / 20261128 / 20261129 / 20261203 /
20261206），但 git master 只停在 `475b6b67`（2026-11-21，README + 1710.config
两个提交），release 说明里的功能改动没有对应的公开提交。本 fork 的处理原则：
**能定位到源码的改动直接落地并在本地验证；上游私有构建流程特有的功能不硬追。**

## 一、仓库差异（可直接合入）

本 fork 与 naoki66/master 的合并基点是 `eadbae0f`（2026-11-11），之后上游只有
两个提交：

- `9a70b257` Update README.md
- `475b6b67` Update 1710.config

已按 475b6b67 的意图把种子配置里的可用项落地（见第二节），README 无实质内容。

## 二、已落地的优化

### 1. 内核配置（release 20261203「补齐 ARM PMU / PMUV3 / BRBE」）

`target/linux/airoha/an7581/config-6.18` 新增：

```
CONFIG_ARM_PMUV3=y          # arm64 默认已开，这里显式固化，避免被种子覆盖
CONFIG_ARM64_BRBE=y         # FEAT_BRBE 分支记录，perf 可用
CONFIG_WATCHDOG_SYSFS=y     # 看门狗 sysfs 接口（/sys/class/watchdog）
```

### 2. 看门狗默认超时 28 秒（release 20261203「修复看门狗」）

新增补丁 `933-drivers-watchdog-airoha-en7581-default-heartbeat-28s.patch`：

- AN7581 WDT 时钟为总线/2（150MHz），28bit 计数器 → 硬件最大超时 28 秒；
- 驱动原本默认 24 秒，改为与厂商固件一致的 28 秒（`WDT_HEARTBEAT` 24→28）。

procd 的 EINVAL 回退属于上游私有构建流程改动（procd 源码未公开在此仓库），
暂不追；驱动侧默认值已经保证 procd 不配置时也是 28 秒。

### 3. 种子配置（release 20261203 的 1710.config 改动）

`1710.config` / `040.config`：

- `CONFIG_KERNEL_DEBUG_INFO_BTF_MODULES=y`
- `CONFIG_KERNEL_MODULE_ALLOW_BTF_MISMATCH=y`
- `CONFIG_BUSYBOX_DEFAULT_FEATURE_EDITING_HISTORY=2000`（原 256）
- `CONFIG_BUSYBOX_DEFAULT_FEATURE_SH_HISTFILESIZE=y`
- `CONFIG_PACKAGE_kmod-nfnetlink-queue=y`（040 之前是 not set）

未采纳：

- `CONFIG_DWARVES=y`：会额外构建 DWARF 工具链，构建时间/体积明显增加，
  对运行无收益，跳过；
- `CONFIG_FEED_app_airoha` → `CONFIG_FEED_naoki66_app`、`helloworld` →
  `easytier`：本 fork 的 feeds 用途不同（保留 luci-app-airoha 与 passwall 源），
  不做重命名。

### 4. mt76

本 fork 已是 2026-11-27 快照（`10be1829`，PKG_RELEASE 7），比 release 里的
「mt76 PKG_RELEASE 13」更新，4 项固件正确性修复等价内容已包含，无需动作。

## 三、未追的上游私有改动

- **OTA 配置兼容代号 3（wipe-config）**：naoki66_app 私有 OTA 体系，
  本 fork 用标准 sysupgrade，不适用；
- **AP 版专属默认配置 / device-gateway / ac_agent 选型**：依赖 naoki66 的
  私有 feed 组合，本 fork 的 AP 由 rc.local 重放 Wi-Fi 布局，不适用；
- **ttyd libwebsockets 5 + libuv**：本 fork 的 ttyd 依赖 `libwebsockets-full`
  （`-DLWS_WITH_LIBUV=ON`），构建变体已一致；如后续 ttyd 出现事件循环问题
  再单独处理；
- **Bootloader OTA（20261206）**：引导程序在独立仓库
  `naoki66/Gemtek-brightspeed-chainloader` 与 `naoki66/uboot-an758x`，
  不在本仓库范围。

## 四、验证（2026-12-11 实测）

- `make target/linux/prepare V=s` → RC=0（含 933 补丁）；
- `make target/linux/compile -j4` → RC=0，内核 6.18.66 编译通过；
- 生成的内核 `.config` 实测确认：
  `CONFIG_PERF_EVENTS=y`、`CONFIG_ARM_PMUV3=y`、`CONFIG_ARM64_BRBE=y`、
  `CONFIG_WATCHDOG_SYSFS=y` 全部生效；
- 驱动源码确认 `WDT_HEARTBEAT 28`（933 补丁已应用）；
- 种子配置实测：`make defconfig` 后 `CONFIG_KERNEL_PERF_EVENTS=y` 保留，
  并正确传递到内核配置。

### 踩坑记录（后续维护注意）

- 内核 PMU/BRBE 依赖 `CONFIG_PERF_EVENTS`，而种子配置原本有
  `# CONFIG_KERNEL_PERF_EVENTS is not set`，会在 configure 阶段把内核的
  PERF_EVENTS 强制关闭（`include/kernel-defaults.mk` 会把 `CONFIG_KERNEL_*`
  迁移成内核配置并追加在合并结果之后）。因此种子里必须显式
  `CONFIG_KERNEL_PERF_EVENTS=y`，否则 target 级 `config-6.18` 里的
  `CONFIG_PERF_EVENTS=y`/PMU/BRBE 会被覆盖掉。
