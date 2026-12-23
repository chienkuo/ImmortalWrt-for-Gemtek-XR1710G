# crysister EIP93 / kTLS 优化移植

移植来源：`crysister/airoha-758x-immortalwrt` `main`，commit
`dd4b36f11a0a9bb66720e14d155c93d7ab3d866c`（2026-12-22）。对应原提交
`88a12f475592`（EIP93/kTLS 包与 arm64 GHASH 补丁）。

## 移植内容

- `package/kernel/eip93`：`kmod-eip93`（release 42，48 个补丁）。
- `package/kernel/eip93-test`：正确性、GCM/SG 与 CTR 吞吐测试模块。
- `package/kernel/ktls`：`kmod-ktls`（release 5，12 个补丁），替换 `kmod-tls`。
- `package/utils/ktls-bench`：kTLS 吞吐测试工具。
- `target/linux/generic/pending-6.18/910-crypto-arm64-ghash-aggregate-four-blocks.patch`
  arm64 GHASH 四块批处理优化，配合 `ghash-ce` 使用。
- `target/linux/generic/backport-6.18/934-v7.1-crypto-inside-secure-eip93-correct-ecb-des-eip93-typo.patch`：
  EIP93 驱动名拼写修正，随上游 crysister 树一并带入。
- `package/kernel/linux/modules/crypto.mk`：让 airoha 的 an7581/an7583 子目标
  复用 `crypto-ghash/aarch64-ce`，安装并自动加载 `ghash-ce.ko`；en7523 不受影响。
- `target/linux/airoha/an7581/config-6.18`：打开 arm64 AES/NEON/Bit-sliced
  实现，供 GCM 的 tag mask、CTR 边界与软件回退使用。
- `1710.config`、`2010.config`、`2010-2g.config`、`040.config`、
  `040-tf.config`、`040-current.config`：改选 `kmod-eip93` 与 `kmod-ktls`，
  取消旧的 `kmod-crypto-hw-eip93`，并显式打开 CBC/ECB/GHASH 依赖。

## 本地适配

- `kmod-eip93` 的 `CONFLICTS` 增加了本仓库原有的
  `kmod-crypto-hw-airoha-eip93`；旧自定义包也反过来拒绝 `kmod-eip93`。
  旧包保留，但所有种子配置都不再选择它。
- 没有修改内核版本。所有补丁都在 Linux 6.18.66 基线上验证过：
  先应用本仓库的 `926-crypto-eip93-use-AES-fallback-for-small-requests.patch`
  和上面的 934 补丁，再应用 48 个 EIP93 补丁、12 个 kTLS 补丁和 GHASH
  补丁，`patch -p1` 均无 fuzz、无拒绝。
- 用 `gmake -o feed-patches defconfig` 对 6 个种子配置逐一解析，均选中
  `kmod-eip93`/`kmod-ktls`，没有新的 Kconfig 递归依赖（`-o feed-patches`
  是因为当前 xray-core 的 feed patch 与本地 feeds 不匹配，与本移植无关）。
- macOS 上无法做 OpenWrt 完整编译，也没有设备实测；本轮只完成了源码移植、
  配置切换和补丁应用验证。

## 上机验证

```sh
lsmod | grep -E 'crypto_hw_eip93|ghash_ce|tls'
grep -i eip93 /proc/crypto | head
dmesg | grep -i eip93
ls /sys/module/crypto_hw_eip93/parameters
```

`/sys/module/crypto_hw_eip93/parameters` 里重点看 `aes_sw_fallback`（新驱动默认
关闭小块回退）、`skcipher_tail_align`、`skcipher_direct_dst`、
`skcipher_profile`。crysister 的 README 提到：最新 GCM/direct-RX 路径有正确性
和 QEMU 验证，但硬件吞吐尚未给出；已经测过的 tail-align 路径曾让 TLS RX 吞吐
下降约 7%–9%。这些开关应先做正确性测试，再做吞吐对比。

需要跑测试时，额外选择 `kmod-eip93-test` 后重新编译固件，例如：

```sh
insmod eip93_test alg=gcm(aes) seed=1708171853 repeats=3 stop_on_failure=1
rmmod eip93_test
```

更完整的测试命令和参数见 `package/kernel/eip93/README.gcm.md`、
`README.direct-rx.md`、`README.profile.md` 以及
`package/kernel/eip93-test/README.md`。
