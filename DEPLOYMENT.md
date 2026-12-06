# video_pipeline 部署文档

所有部署动作只用一个脚本：`scripts/deploy.sh`。它在 PC/控制机上执行，通过 SSH 管理任意数量的 RK3588 板卡。

## 一、板卡侧目录模型

```
/opt/video_pipeline/
├── releases/
│   ├── 20261109_1008_f395206/     # 一个版本一个目录，永不原地覆盖
│   └── 20261110_0920_ab12cd3/
├── current -> releases/<版本>      # 唯一切换点：换版本 = 换软链
├── config.json                     # 持久化，deploy 永不覆盖
├── VERSION
└── logs/
```

- 启停只走 systemd（`video_pipeline.service`），不用 nohup/run.pid。
- 新版本解压 → 健康检查 → 失败自动切回上一版本。
- 只保留最近 `KEEP_RELEASES`（默认 3）个版本。

## 二、前提

| 项目 | 要求 |
|------|------|
| 控制机 | Linux，装有 `ssh`、`scp`、`python3`、`base64` |
| 板卡 | Ubuntu 22.04 / aarch64，`/opt/video_pipeline` 可写（root） |
| 登录 | 推荐配置 SSH key；没有 key 时用 `FLEET_PASS`（需要 `sshpass`） |

首次使用先生成配置与清单：

```bash
./scripts/deploy.sh init
```

会创建两个本地文件（不要提交到代码库）：

- `scripts/deploy.conf`：`SERVER_IP`、`BOARD_USER`、`PARALLEL`、`KEEP_RELEASES`、`SSH_KEY`、`FLEET_PASS`
- `scripts/deploy_inventory.tsv`：板卡清单，列顺序 `ip  sn  group  user  note`

## 三、快速上手

```bash
# 1) 登记板卡（SN 决定心跳端口与推流端口）
./scripts/deploy.sh add 10.88.103.86  --sn SN0001 --group lab
./scripts/deploy.sh add 10.88.103.87  --sn SN0002 --group lab
./scripts/deploy.sh list

# 2) 编译（在 build/ 下），然后打包
cd build && env -u LD_LIBRARY_PATH make -j$(nproc) && cd ..
./scripts/deploy.sh build            # 自动版本号；也可 build --ver v1.2.3

# 3) 首次上机：下发 config.json + 安装 + 启动
./scripts/deploy.sh provision --all

# 4) 之后每次升级
./scripts/deploy.sh deploy --all [--parallel 8] [--dry-run]

# 5) 巡检 / 状态
./scripts/deploy.sh healthcheck --all
./scripts/deploy.sh status --all
```

端口规则由 SN 推导，`list` 会直接显示：

```
IP               SN        分组     用户     heartbeat        推流端口
10.88.103.86     SN0001    lab        firefly    5001             6000/6001
```

`heartbeat = 5000 + N`，`DVS = 6000 + 2(N-1)`，`USB = DVS + 1`。

## 四、命令表

| 命令 | 用途 |
|------|------|
| `init` | 生成 `deploy.conf` 与板卡清单 |
| `add <ip> --sn SN0001 [--group g] [--user u] [--note x]` | 登记板卡 |
| `list` | 列出清单及推导出的端口 |
| `build [--ver X]` | 打包成 `build/video_pipeline_<版本>_<架构>.tar.gz` + `.sha256` |
| `render <ip> [--out f]` | 只渲染该板卡的 config.json（不联网） |
| `provision --all` | 首次部署：下发配置 + 安装 + 启动 |
| `deploy --all` | 批量升级（并发，失败自动回滚） |
| `healthcheck --all` | 巡检：systemd、双路 stats 新鲜度、丢帧、积压、带宽、error |
| `status --all` | 版本 / active / 启动时间 / 最近 stats / CMA 剩余 |
| `rollback <ip>` | 切回上一版本并重启 |
| `logs <ip> [-f]` | 查看远端日志 |
| `fetch-logs --all [--dest 目录]` | 批量收集日志到本地（默认 `build/logs_collected/`） |
| `config <ip> --path a.b --value v [--no-restart]` | 改远端 config.json 任意字段并重启 |

通用参数：`--all` / `--group <g>` / 直接列 IP，`--parallel N`，`--dry-run`，`--pkg <tar.gz>`（指定发布包）。

## 五、配置管理

`deploy` 只更新二进制与依赖，**不会覆盖** `/opt/video_pipeline/config.json`；配置只由 `provision`（首次）和 `config`（改字段）写入，写入前自动备份为 `config.json.bak.<时间戳>`。

```bash
# 改单板某个字段
./scripts/deploy.sh config 10.88.103.86 --path heartbeat.port --value 5005

# 数组字段支持下标或 name
./scripts/deploy.sh config 10.88.103.86 --path 'channels[usb_camera].encoder.bitrate' --value 8000000

# 批量改（同一值写到所有板卡）
./scripts/deploy.sh config --group lab --path maintenance_reboot.enabled --value true
```

值类型自动推断：`123` → 整数，`1.5` → 小数，`true/false` → 布尔，`null` → null，其它按字符串。

## 六、失败与回滚

`deploy` 每台独立执行：上传 → 解压 → 切软链 → 重启 → 健康检查（最多 60s）。

- 健康检查不通过：自动切回上一版本并再次检查，结果打印在汇总表里。
- 汇总表 `FAILED` 的那几台会打印最后 12 行日志。
- 没有上一版本时 `rollback` 会明确报错，需要人工介入。

健康检查项目：systemd active、双路启动完成（进程运行 <10min 时校验）、DVS/USB stats 新鲜度 ≤15s、`dropped=0`、backlog、两路推流带宽 >0、近期无 error（白名单 `MPP_ENC_HDR_SYNC`）。

## 七、旧脚本

`manage_boards.sh`、`pack_runtime.sh`、`pack_deps.sh`、`deploy_deps.sh`、`pull_logs.sh`、`set_config.sh`、`set_server_ip.sh` 已整体被 `deploy.sh` 取代，移到 `scripts/legacy/` 只作历史参考，不要再用于部署。

`scripts/run.sh` 只用于开发机上直接跑 `build/video_pipeline`，systemd 单元已不依赖它。

## 八、故障排查

| 现象 | 排查方法 |
|------|---------|
| `Permission denied (publickey)` | 先 `ssh-copy-id`，或在 `deploy.conf` 里设 `FLEET_PASS`（需 `sshpass`） |
| `上传失败` | 检查网络、`df -h`、发布包是否存在 |
| `healthcheck` 报 `DVS stats 异常` | `deploy.sh logs <ip>`，确认 DVS 是否枚举到、CMA 是否耗尽（`status` 看 `cma_free`） |
| `双路启动完成` 失败 | 启动日志里找 `No Dvsense camera found` / `prepare failed`，多为 USB 供电或 udev 规则未生效 |
| 部署后进程反复重启 | `systemctl status video_pipeline`；多半是 `LD_LIBRARY_PATH` 或 `DVSENSE_SHARE` 指向的 `current` 软链异常 |
| 需要回退 | `./scripts/deploy.sh rollback <ip>`，或 `deploy --pkg <旧包>` |
