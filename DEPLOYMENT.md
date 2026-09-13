# video_pipeline 部署使用文档

本文档说明如何把在开发机上调试完成的 video_pipeline 工程批量部署到 10 台 RK3588（Ubuntu）板卡，并通过 `manage_boards.sh` 进行集中管理。

最新版脚本支持两种连接方式：
- **ADB 模式（USB）**：用于新板卡首次部署，无需网络/IP，适合出厂初始化
- **SSH 模式（网络）**：用于已部署板卡的日常运维

---

## 一、整体流程概览

```
开发机（已调试完成）                    10 台目标板卡
┌───────────────────────┐               ┌──────────────┐
│ 1. pack_runtime.sh    │               │ 出厂新板卡   │
│    生成运行时tar.gz    │               │ (无IP/网络)  │
│                       │               │              │
│ 2. manage_boards init │               │              │
│                       │   ┌──USB────→ │→ 分配静态IP  │
│ 3. 阶段A：ADB 首次部署 │   │           │  部署运行时  │
│    provision adb      │──┘           │  启动服务    │
│    (逐台 USB 连接)     │               │              │
│                       │               │ 已部署板卡    │
│ 4. 阶段B：SSH 日常运维 │               │ (有静态IP)   │
│    deploy-all         │──SSH+SCP────→ │→ 更新软件    │
│    push-config / logs │←──SSH─────────│  配置/日志   │
│    start-all 等       │               │              │
└───────────────────────┘               └──────────────┘
```

**两阶段两路径：**
- **阶段A · 首次部署路径（ADB/USB）**：`pack_runtime.sh` → `init` → `provision adb`（逐台 USB 连接，分配静态IP + 部署 + 启动）
- **阶段B · 日常运维路径（SSH/网络）**：`deploy-all`（批量更新软件）/ `push-config` / `logs` / `start-all` 等

> ADB 与 SSH 两条路径并不互斥：板卡在 USB 连接期间可用 ADB 命令，接入网络后可同时用 SSH 命令。

---

## 二、前提条件

| 项目 | 要求 |
|------|------|
| 运行环境 | 在开发用 RK3588（Ubuntu）或 WSL 上运行管理脚本 |
| 运行时包 | 已执行 `./scripts/pack_runtime.sh`，生成 `build/video_pipeline_runtime_aarch64.tar.gz` |
| SSH 工具（日常运维） | `sudo apt install sshpass` |
| ADB 工具（首次部署） | `sudo apt install android-tools-adb` |
| USB 数据线 | ADB 首次部署时连接开发机与板卡（建议带屏蔽的优质线） |
| 网络环境 | 阶段B（SSH 运维）需要开发机与 10 台板卡在同一局域网 |
| 板卡账号 | 所有板卡 用户名/密码 = `firefly` / `firefly` |

> 依赖检查改为按需：执行 ADB 命令时仅检查 `adb`，执行 SSH 命令时仅检查 `sshpass`，互不影响。

---

## 三、配置说明

打开 `scripts/manage_boards.sh` 顶部「可编辑配置」区，按实际网络修改：

```bash
START_IP="192.168.1.100"         # 起始IP（第1台板卡分配此IP，后续自动 +1 递增）
GATEWAY="192.168.1.1"            # 网关
NETMASK_CIDR="24"                # 子网掩码 (CIDR)
DNS_SERVERS="8.8.8.8 114.114.114.114"
BOARD_USER="firefly"             # 板卡SSH用户名
BOARD_PASS="firefly"             # 板卡SSH密码
INSTALL_DIR="/opt/video_pipeline" # 板卡上的安装目录
NET_INTERFACE="eth0"             # 网卡接口名（不确定时在板卡上执行 ip link 查看）
RUNTIME_PKG=""                   # 运行时包路径（留空则自动查找 build/ 目录）
ADB_DEVICE=""                    # ADB设备序列号（留空自动选择第一个；多设备时用 adb-devices 查看）
ADB_SUDO=""                      # ADB shell 特权命令前缀（adb shell 默认 root 留空；需 sudo 则填 "sudo"）
```

> 网卡名：RK3588 默认 `eth0`，若板卡使用其它名称（如 `enP2p*`、`end0`），务必修改 `NET_INTERFACE`，否则静态 IP 配置无效。

**ADB 配置说明：**
- `ADB_DEVICE`：留空时脚本自动选择 `adb devices` 列出的第一台设备；多设备同时连接时建议显式指定序列号（可由 `adb-devices` 命令查看），避免误操作到其它板卡。
- `ADB_SUDO`：决定 ADB shell 执行特权命令（如 `tar`、`chown`、`cp`、`netplan apply`）时是否加 `sudo`。
  - 多数 RK3588 系统 `adb shell` 默认即为 root，此时**留空**即可。
  - 若板卡 `adb shell` 落地为普通用户且需通过 sudo 提权，则填 `ADB_SUDO="sudo"`。
  - `provision adb` 内的部署/设置IP流程会自动在所有特权命令前拼接此前缀。

---

## 四、IP 分配机制

### 1. 分配规则

- **起始IP**：由 `START_IP` 指定（如 `192.168.1.100`）。
- **自动递增**：每执行一次 `provision`（无论 ADB 或 SSH 模式），自动分配「已分配的最高 IP + 1」。
  - 第 1 台 → `192.168.1.100`
  - 第 2 台 → `192.168.1.101`
  - …
  - 第 10 台 → `192.168.1.109`
- **下界保护**：即使没有任何已部署记录，下一次分配也不会低于 `START_IP`。
- **状态持久化**：已分配的 IP 记录在 `scripts/.boards_state` 文件中，逐行存储，重启开发机不会丢失。

### 2. 静态IP配置方式

通过 netplan 写入 `/etc/netplan/01-static.yaml` 并执行 `netplan apply`，IP 即时生效。
- **SSH 模式**：`netplan apply` 会切换 IP，SSH 连接会断开，脚本已自动等待并验证新 IP 连通性。
- **ADB 模式**：ADB 走 USB 通道，`netplan apply` 切换网卡 IP **不会**影响 USB 连接，部署流程无需中断即可继续。

### 3. 进度查看

```bash
./scripts/manage_boards.sh next-ip
```

输出示例：

```
==== IP 分配进度 ====
[INFO] 起始IP:       192.168.1.100
[INFO] 下一个待分配: 192.168.1.103
[INFO] 已部署数量:   3 台

已分配IP列表:
   1  192.168.1.100
   2  192.168.1.101
   3  192.168.1.102
```

如需查看每台板卡的在线状态（仅 SSH 联网板卡），使用：

```bash
./scripts/manage_boards.sh list
```

---

## 五、首次部署流程（10 台板卡 · 推荐 ADB 模式）

### 第 1 步：生成运行时包（开发机）

```bash
cd /path/to/video_pipeline
./scripts/pack_runtime.sh
# 产物：build/video_pipeline_runtime_aarch64.tar.gz
```

### 第 2 步：初始化管理脚本

```bash
chmod +x scripts/manage_boards.sh
./scripts/manage_boards.sh init
```

### 第 3 步：逐台 ADB 首次部署（USB 连接）

> 新板卡出厂时通常没有可用 IP，**推荐使用 ADB 模式**：每台板卡用 USB 数据线连接到开发机，无需网络即可完成分配 IP + 部署 + 启动全流程。

逐台操作流程：

```bash
# === 第 1 台 ===
# 1) USB 连接板卡，确认设备已识别
./scripts/manage_boards.sh adb-devices

# 2) ADB 首次部署（自动分配 192.168.1.100）
./scripts/manage_boards.sh provision adb

# 3) 拔下 USB，接下一台板卡

# === 第 2 台 ===
./scripts/manage_boards.sh adb-devices
./scripts/manage_boards.sh provision adb
# → 自动分配 192.168.1.101

# ... 重复 10 次，依次分配 .100 ~ .109
```

如有多台设备同时 USB 连接，可通过序列号指定目标：

```bash
./scripts/manage_boards.sh provision adb 0123456789abcdef
```

每次 `provision adb` 自动完成 4 件事：
1. 通过 netplan 设置静态 IP（ADB 不受 IP 切换影响，继续部署）
2. `adb push` 运行时包并解压到 `/opt/video_pipeline/`
3. 启动服务（nohup + pidfile）
4. 记录到 `scripts/.boards_state`

### 第 4 步：确认进度

```bash
./scripts/manage_boards.sh next-ip   # 查看递增到哪了、已部署哪些IP
./scripts/manage_boards.sh list       # 板卡接入网络后，查看在线状态
```

### 第 5 步：将板卡接入网络，转入 SSH 日常运维

板卡 USB 部署完毕后接入局域网，即可用分配到的静态 IP 进行 SSH 运维（详见第六节）。

### 备选：SSH 模式首次部署（板卡已有 IP 时）

如板卡已通过其它方式获取到可用 IP，可跳过 USB，直接用 SSH 模式：

```bash
./scripts/manage_boards.sh provision 192.168.1.50
# → 自动分配新静态IP + 部署运行时 + 启动服务
```

---

## 六、日常运维操作（SSH 模式）

板卡首次部署完成并接入网络后，日常运维均通过 SSH 进行。

### 1. 批量更新软件（所有板卡重新部署最新运行时包）

```bash
# 1. 先在开发机重新打包
./scripts/pack_runtime.sh

# 2. 一键批量部署到所有 10 台
./scripts/manage_boards.sh deploy-all
```

### 2. 配置管理

```bash
# 下发 config.json 到某台板卡
./scripts/manage_boards.sh push-config 192.168.1.100
# 下发自定义文件
./scripts/manage_boards.sh push-config 192.168.1.100 /path/to/my_config.json

# 读取板卡上的 config.json 到本地
./scripts/manage_boards.sh pull-config 192.168.1.100
# → 保存为 ./config_192_168_1_100.json
```

### 3. 服务控制

```bash
./scripts/manage_boards.sh start 192.168.1.100     # 启动
./scripts/manage_boards.sh stop 192.168.1.100      # 停止
./scripts/manage_boards.sh restart 192.168.1.100   # 重启
./scripts/manage_boards.sh status 192.168.1.100    # 状态
```

### 4. 日志管理

```bash
# 实时查看日志（Ctrl+C 退出）
./scripts/manage_boards.sh logs 192.168.1.100

# 清除日志文件
./scripts/manage_boards.sh clear-logs 192.168.1.100
```

### 5. 批量操作

```bash
./scripts/manage_boards.sh start-all    # 批量启动所有板卡
./scripts/manage_boards.sh stop-all     # 批量停止所有板卡
./scripts/manage_boards.sh list         # 列出所有板卡及在线状态
./scripts/manage_boards.sh next-ip      # 查看IP分配进度
```

---

## 七、命令速查表

### 首次部署（ADB / SSH 通用）

| 命令 | 用途 |
|------|------|
| `init` | 初始化状态文件 |
| `provision adb [serial]` | ADB 首次部署（USB 连接的新板卡，分配静态IP + 部署运行时 + 启动服务） |
| `provision <当前IP>` | SSH 首次部署（已有网络IP的板卡，分配静态IP + 部署运行时 + 启动服务） |
| `set-ip adb [新IP]` | ADB 模式：仅设置静态IP（不部署软件） |
| `set-ip <当前IP> [新IP]` | SSH 模式：仅设置静态IP（不部署软件） |
| `next-ip` | 查看IP分配进度 |
| `list` | 列出所有已部署板卡及在线状态（SSH） |

### ADB 命令（USB 连接时使用，无需网络）

| 命令 | 用途 |
|------|------|
| `adb-devices` | 列出已连接的 ADB 设备 |
| `adb-shell` | 进入 ADB 交互式 shell（输入 exit 退出） |
| `adb-deploy` | 通过 ADB 重新部署运行时到当前板卡 |
| `adb-start` | 通过 ADB 启动服务 |
| `adb-stop` | 通过 ADB 停止服务 |
| `adb-restart` | 通过 ADB 重启服务 |
| `adb-status` | 通过 ADB 查看服务状态 |
| `adb-logs` | 通过 ADB 实时查看日志（Ctrl+C 退出） |
| `adb-clear-logs` | 通过 ADB 清除日志文件 |
| `adb-push-config [本地文件]` | 通过 ADB 下发 config.json |
| `adb-pull-config [保存路径]` | 通过 ADB 读取 config.json |

### SSH 命令（网络连接时使用，日常运维）

| 命令 | 用途 |
|------|------|
| `deploy <host>` | 重新部署运行时到单台板卡（更新软件） |
| `deploy-all` | 批量重新部署到所有板卡 |
| `push-config <host> [文件]` | 下发 config.json |
| `pull-config <host> [路径]` | 读取 config.json |
| `start <host>` | 启动服务 |
| `stop <host>` | 停止服务 |
| `restart <host>` | 重启服务 |
| `status <host>` | 查看服务状态 |
| `logs <host>` | 实时查看日志（Ctrl+C 退出） |
| `clear-logs <host>` | 清除日志文件 |
| `start-all` | 批量启动所有板卡 |
| `stop-all` | 批量停止所有板卡 |

---

## 八、注意事项

1. **两阶段衔接**：新板卡出厂时通常没有可用 IP，**推荐先用 ADB 模式**完成首次部署（分配静态IP + 部署 + 启动），再将板卡接入网络，转入 SSH 日常运维。
2. **ADB 走 USB 不受网络切换影响**：`provision adb` 执行 `netplan apply` 切换网卡 IP 时，USB 通道不会断开，部署流程可连续完成；与之相对，SSH 模式会在 IP 切换时短暂断连并由脚本自动重试。
3. **ADB_SUDO 配置说明**：
   - 默认 `adb shell` 即为 root 的板卡（多数 RK3588 系统），`ADB_SUDO` 留空即可。
   - 若 `adb shell` 落地为普通用户，需将 `ADB_SUDO="sudo"`，否则 `tar`/`chown`/`cp`/`netplan apply` 等特权命令会失败。
   - 该前缀仅作用于 ADB 命令，不影响 SSH 模式（SSH 模式始终用 `sudo`）。
4. **多设备并连时务必指定 ADB_DEVICE**：`ADB_DEVICE` 留空时脚本默认选择第一台设备；同时连接多台板卡时建议通过 `provision adb <serial>` 显式指定，或在脚本顶部固定 `ADB_DEVICE`。
5. **IP 递增下界**：下一个待分配 IP 永远 ≥ `START_IP`，即使状态文件被清空，也会从 `START_IP` 重新开始。
6. **网卡名**：默认 `eth0`，不同批次板卡可能不同，部署前先在一台板卡上执行 `ip link` 确认。
7. **服务管理方式**：采用 nohup + pidfile，不依赖 systemd：
   - PID 文件：`/opt/video_pipeline/run.pid`
   - 日志目录：`/opt/video_pipeline/logs/`
8. **deploy 与 config 的关系**：`deploy` / `adb-deploy` 会覆盖二进制和依赖库。若运行时包内带 `config.json`，会被覆盖。如需保留板卡上的配置，建议先 `pull-config` / `adb-pull-config` 备份，部署后再 `push-config` / `adb-push-config` 恢复。
9. **状态文件**：`scripts/.boards_state` 是 IP 分配的唯一数据源，切勿手动误删；如需重新分配，删除该文件后重新 `init`。

---

## 九、故障排查

| 现象 | 排查方法 |
|------|---------|
| `adb-devices` 显示为空 / `List of devices attached` 后无设备 | 检查 USB 数据线（建议带屏蔽的优质线）、板卡是否已通电、`lsusb` 是否识别到设备；必要时执行 `adb kill-server && adb start-server` |
| ADB 设备显示为 `unauthorized` | 板卡屏幕弹窗授权对话框，勾选“始终允许”并确定；或板卡 USB 调试未开启，需在系统设置中开启 |
| ADB 模式下 `tar`/`chown`/`netplan apply` 报 Permission denied | `adb shell` 非 root，编辑脚本顶部 `ADB_SUDO="sudo"` 后重试 |
| `provision adb` 误操作到其它板卡 | 同时连接多台设备时未指定序列号；用 `provision adb <serial>` 指定目标，或在脚本顶部设置 `ADB_DEVICE` |
| `provision <当前IP>`（SSH）后无法连接新 IP | 确认 `NET_INTERFACE` 正确；在板卡本地执行 `ip a` 查看；检查 `netplan apply` 是否成功 |
| `deploy` / `deploy-all` 上传失败 | 检查网络连通性、板卡是否在线（`list`）、磁盘空间 `df -h` |
| 服务启动后立即退出 | `logs` / `adb-logs` 查看报错；常见为依赖库缺失或配置文件路径不对 |
| `list` 显示离线但板卡在运行 | 检查防火墙、SSH 服务 `systemctl status ssh` |
| IP 分配错乱 | 删除 `scripts/.boards_state` 重新 `init`，逐台重新 `provision` |
