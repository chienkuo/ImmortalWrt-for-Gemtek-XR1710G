# ONT 桥接/卸载残留导致 NAS 与 AP 上联异常（2026-12-08）

涉及设备：

- 光猫/路由器 192.168.215.1（Nokia XG-040G-MD，AN7581，ImmortalWrt 6.18.60）
- AP 192.168.215.2（Gemtek XR1710G，wan 口上联光猫 lan1，2.5G）
- NAS 192.168.215.5（fnOS，RTL8111/r8169，enp1s0，接光猫 lan2）

## 一、NAS 断网（lan2 链路 UP 但零流量）

### 现象

- NAS 侧：`enp1s0` UP、IP 192.168.215.5/24、默认路由 192.168.215.1 均正确，
  但 `ping 192.168.215.1` 返回 `Destination Host Unreachable`，SSH 不可达；
- NAS 内核曾持续刷 `r8169 ... rtl_rxtx_empty_cond == 0` 和
  `NETDEV WATCHDOG: CPU:1 transmit queue 0 timed out`；
- 重载 r8169 并冷启动后刷屏停止，但仍不通。

### 关键实测

| 测试 | 结果 |
|---|---|
| NAS ↔ Mac 直连（另一根线） | 1000baseT/Full，ping6 3/3，RX 计数正常增长 |
| NAS 接 lan2（两根不同网线） | 链路 100F，NAS RX=0，只发不收 |
| NAS 接 lan3 | 链路 1000F/Full，master-slave=master |
| 光猫侧 lan2/lan3 | `Link detected: yes`，但 FDB 学不到 NAS MAC，ARP FAILED |
| 光猫 FDB | NAS MAC 以 `70:85:c2:77:43:6a dev lan3 self` 形式存在，在线 `bridge fdb del` 报 `No such file or directory` |
| 光猫重启后 | ping 3/3、ARP REACHABLE、FDB 正常学习、NAS SSH 22 / SOCKS 1080 恢复 |

### 判断

- NAS 网卡与内核已排除（直连千兆双向正常）；
- 故障在光猫侧：端口链路抖动（100M → down → 1G）后，桥接 FDB 停在
  “本地 self 条目 + 无学习条目”的残留状态，数据面被黑洞；
- 软件层 `bridge fdb flush` / 端口 down-up 都无法清除，重启才恢复，
  说明残留不只在软件 FDB，交换/PPE 硬件表也参与了。

### 处理

- 光猫硬重启后 NAS 恢复，当前接 lan2、1000F 稳定；
- 试装过 `/usr/bin/nas-watchdog`（定时 ping 不通就 flush FDB/重启 lan2）和
  `/etc/hotplug.d/net/20-lan-fdb-flush`，经评估**已删除**：看门狗会在 NAS
  正常重启时误动作，且不能清硬件表，属于治标；
- 光猫 `/etc/sysupgrade.conf` 恢复为保留 `/etc/config/` 与 `/etc/crontabs/`；
- `arpbind` 配置为空（enabled=0），与本次无关；`passwall` 中 NAS MAC 仅作为
  分流来源匹配，不参与 FDB。

## 二、AP 上联网线拔插后网络不恢复

### 现象

- 拔插光猫 lan1 上联的 AP 网线后，光猫 lan1 与 AP wan 两侧都能重新协商到
  **2.5G/Full、Link detected: yes**，但 AP 下的客户端上不了网；
- 现有 `rc.local` 里的 lan1 down/up 只在**开机**执行，热拔插无效；
- 用户侧脚本（FDB flush、端口 down/up）已证实不能恢复。

### 现场数据

- 光猫 lan1 有 **17 条 bridger L2 卸载 FDB**（AP 下客户端 MAC，均带 `offload`）；
- bridger 源码：端口状态变化时 `__device_update()` 会 `device_clear_flows(dev)`
  清自己的流，但**不会清 AN7581 交换/PPE 的硬件 L2B 表项**；
- 开机时 lan1 bounce 后 PHY 重新注册
  （`PHY [mt7530-0:0f] driver [Airoha EN8811H]` → `2.5Gbps/Full`），
  交换/PPE 随之重新初始化，所以开机脚本有效；热拔插只触发 link 变化，
  交换/PPE 不重初始化，残留 L2B/PPE 表项造成黑洞。

### 待办

- 受控复现：拔插 AP 上联网线，同时抓光猫与 AP 的
  `bridge fdb`（offload）、PPE L2B/5T 绑定、端口 link 状态，定位残留层级；
- 修复方向：
  1. 端口 link up 钩子：清对应 PPE L2B 表项（需要内核 PPE 驱动提供 flush 接口，
     或触发 bridger 重启 + PPE 重载）；
  2. 驱动级：mt7530/DSA 端口 down 通知里同步 invalidate PPE L2B 条目（根因修复）。

## 三、其他记录

- 光猫 lan2 曾出现只协商 100M（两根线）、换 lan3 + 好线后 1000F，判断为
  线缆/端口接触问题，与第二节的 2.5G 上联问题独立；
- 期间执行过光猫 `rc.local`，其开机 lan1 bounce 会中断 AP 上联约 2 秒，
  不要在生产时段手动执行 `sh /etc/rc.local`；
- 光猫当前状态：PPPoE 在线、PPE 硬件流正常、bridger 运行、lan1/lan2 均 UP。

## 四、受控复现结果（2026-12-08 20:30-20:36）

### 1. AP 上联网线拔插（光猫 lan1）

监控在光猫和 AP 两侧每秒采样，结果：

| 时间 | 光猫 lan1 | 光猫 offload | ping AP | AP wan | AP offload | ping 光猫 |
|---|---|---|---|---|---|---|
| 20:30:54 | up | 18 | 0 | up | 2 | 0 |
| 20:30:56 | **down** | **0** | 0 | down | 0 | 0 |
| 20:31:00 | down | 0 | 0 | **up** | 0 | 0 |
| 20:31:02 | **up** | 7 | **1** | up | 2 | **1** |
| 20:31:13 | up | 13 | 1 | up | 2 | 1 |

- 断开时两侧 bridger 的 L2 offload 条目都清到 0，恢复后重新学习；
- **约 8 秒内双向恢复**，本次未复现“残留黑洞”；
- 之前失败更可能是链路未重建（EN8811H PHY）或拔插发生在重启窗口内。

### 2. NAS 换 LAN 口（lan2 → lan3）

| 时间 | lan2 | lan3 | NAS ping | FDB（70:85:c2:77:43:6a）|
|---|---|---|---|---|
| 20:35:27 | up | down | 0（拔出）| 旧条目仍在 lan2 |
| 20:35:29 | down | down | 0 | 只剩 `dev lan2 self` |
| 20:35:33 | down | up | 1 | `dev lan3 master br-lan` + `dev lan3 self` |
| 20:35:35+ | down | up | 1 | vlan1 + master + `self` 都在 lan3 |

- MAC 正常迁移到新端口，**约 6 秒内恢复**；
- `self`（本地 FDB）条目**跟随设备 MAC 换端口**，且在正常状态下也存在，
  属于 DSA/交换芯片的本地条目，不是故障残留；
- 代码侧 `handle_neigh()`/`fdb_set_device()` 已覆盖换口时的流清理与重建，
  本次实测也证明该路径正常。

### 3. 结论与后续

- 换口/拔插路径本身正常，之前 NAS 不通的主因仍是链路协商（100M）与
  r8169 发送挂死的叠加，桥接/卸载代码不需要为换口单独修改；
- NAS 现接 lan3，运行一段时间后复测；若再次出现“链路 UP 但零流量”，
  用同一套每秒采样（lan 端口/offload/PPE/ping）抓现场再定位。
