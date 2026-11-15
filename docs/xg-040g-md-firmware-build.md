# XG-040G-MD / XG-140G-MD 固件构建记录（2026-11-15）

XG-140G-MD 与 XG-040G-MD 是同一块板（140G 多了贴片的语音 IC + SIP 口），
本仓库用 `nokia_xg-040g-md-ubi` 设备定义出固件，刷到 140G-MD 上设备页显示 XG-040G-MD。

## 产物

| 项目 | 值 |
|---|---|
| 文件 | `immortalwrt-naoki66-snapshot-airoha-an7581-nokia_xg-040g-md-ubi-squashfs-sysupgrade.itb` |
| 大小 | 89 362 748 字节 |
| sha256 | `df7671df13da784cae7c542f7b7f7a38d15c52f2e0e1572dfaac2eed5293692d` |
| 版本串 | `2026-11-15-b1113621f5-b1113621f5` |

本机副本：`~/Desktop/xg040g-firmware/`。

镜像内含 EPON/ONU 组件（来自 `pon_drivers` / `onu_config` 两个 feed）：

```
airoha-ponctl       0.2.0
airoha-pond         0.3.0
kmod-airoha-en7572  6.18.60-r12
kmod-airoha-xpon    6.18.60-r68
luci-app-onu        0.1.0-r26
luci-app-pon-status 0.1.0-r13
```

## 构建环境

- colima + nerdctl 容器 `xrbuild`（aarch64），仓库挂在 `/work/repo`
- 种子配置：`040.config`（`CONFIG_TARGET_airoha_an7581_DEVICE_nokia_xg-040g-md-ubi=y`）

## 在 arm64 构建机上需要的四处修正

1. **swig 缺失**（u-boot 预检）：
   ```sh
   nerdctl exec -u 0 xrbuild apt-get install -y swig
   ```
2. **Go 自举**：arm64 不能跑 `golang-bootstrap`（`go-bootstrap cannot be installed on linux/arm64`）。
   复用已构建的 host Go 作外部自举：
   ```
   # CONFIG_GOLANG_BUILD_BOOTSTRAP is not set
   CONFIG_GOLANG_EXTERNAL_BOOTSTRAP_ROOT="/work/repo/staging_dir/hostpkg/lib/go-1.27"
   ```
3. **naive outbound / libcronet**：与 1710 的可用配置对齐（libcronet 在该树无法构建）：
   ```
   # CONFIG_PACKAGE_libcronet is not set
   # CONFIG_SING_BOX_BUILD_NAIVE_OUTBOUND is not set
   # CONFIG_XRAY_CORE_NAIVE is not set
   ```
4. **luci-app-onu 依赖不存在的 kmod**：`kmod-nf-conntrack-bridge` 在 ImmortalWrt 树里没有包
   （内核 `CONFIG_NF_CONNTRACK_BRIDGE=y` 内建），用
   `patches/feeds/onu_config/luci-app-onu/100-drop-missing-kmod-nf-conntrack-bridge.patch`
   去掉该打包依赖。

## 刷机

设备到手后（原厂开 telnet → 备份 → 写 tcboot → U-Boot Web 刷），或从已有 OpenWrt：

```sh
sysupgrade -T /tmp/xg040g.itb        # 先验证
sysupgrade -c /tmp/xg040g.itb        # 保留配置升级
```

## 刷好之后切 10G-EPON

```sh
ponctl mode set epon-10g-1g
ponctl mode show
```

LuCI：**ONU → 认证** → `auth_mode = LOID`，`loid = <已隐去>`，密码先留空；
到 O5 即注册成功，否则再补宽带账号/密码。
