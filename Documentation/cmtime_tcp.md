# cmtime_tcp 双机同步建联测试

`cmtime_tcp` 使用一个 TCP 管理连接交换两端 RC QP 的 QPN、PSN、
LID/GID 和 MTU，随后在每端同步执行 QP 创建以及 INIT、RTR、RTS
状态转换。一个进程逐个完成本阶段的所有 QP，再进入下一阶段。
每端共享 PD 和 CQ。计时和统计列沿用 `cmtime` 的形式。

## 两端编译

在服务器 A 和 B 上执行以下命令。

```bash
git clone https://github.com/fengjiuko/rdma-core-hyf.git
cd rdma-core-hyf
EXTRA_CMAKE_FLAGS="-DNO_PYVERBS=1 -DNO_MAN_PAGES=1" ./build.sh
./build/bin/cmtime_tcp -h
```

已有工作副本可先执行 `git pull --ff-only`，再编译。

## 单次双机测试

示例采用 RoCE。服务器 A 的 TCP 管理地址为 `192.0.2.10`，
两端 RDMA 设备为 `mlx5_0`、RDMA 端口为 `1`。
A 的本地 GID 索引为 `3`，B 为 `5`。请替换成实际配置。
两端选用同一 RoCE 版本且彼此可达的 GID。

先在服务器 A 启动服务端。

```bash
./build/bin/cmtime_tcp -d mlx5_0 -i 1 -g 3 \
    -b 192.0.2.10 -p 18515 -c 100 -t 60
```

看到 `Listening on TCP` 后，在服务器 B 启动客户端。

```bash
./build/bin/cmtime_tcp -d mlx5_0 -i 1 -g 5 \
    -p 18515 -c 100 -t 60 192.0.2.10
```

使用 InfiniBand 本地 LID 路由时，省略两端的 `-g`。
双方的 `-c` 和 `-p` 必须一致，设备名和 GID 索引按各端配置填写。

## 扫描 0～100 连接

下面脚本在服务器 B 执行，通过已配置好的 SSH 别名 `rdma-server-a`
启动 A 的服务端。每个连接数重复 5 次，一共运行 505 对进程。
脚本先等待服务端的监听日志，再启动客户端。双端日志保存在 B 的新目录中。

将以下内容保存为 `sweep-cmtime-tcp.sh`，调整开头的配置，然后运行
`bash sweep-cmtime-tcp.sh`。

```bash
#!/usr/bin/env bash
set -euo pipefail

SERVER_SSH=rdma-server-a
SERVER_IP=192.0.2.10
REMOTE_DIR=/opt/rdma-core-hyf
BIN="$(pwd)/build/bin/cmtime_tcp"
SERVER_DEVICE=mlx5_0
CLIENT_DEVICE=mlx5_0
SERVER_RDMA_PORT=1
CLIENT_RDMA_PORT=1
SERVER_GID=3
CLIENT_GID=5
TCP_PORT=18515
REPEATS=5
OUT="$(mktemp -d cmtime-tcp.XXXXXXXX)"

# InfiniBand 本地 LID 路由时，将两个数组改为 ()。
SERVER_GID_ARGS=(-g "$SERVER_GID")
CLIENT_GID_ARGS=(-g "$CLIENT_GID")

server_pid=
trap 'if [[ -n "$server_pid" ]]; then kill "$server_pid" 2>/dev/null || true; fi' EXIT

for n in $(seq 0 100); do
    for repeat in $(seq 1 "$REPEATS"); do
        server_log="$OUT/server-n$n-r$repeat.log"
        client_log="$OUT/client-n$n-r$repeat.log"
        ssh -o BatchMode=yes "$SERVER_SSH" \
            "cd '$REMOTE_DIR' && exec ./build/bin/cmtime_tcp \
             -d '$SERVER_DEVICE' -i '$SERVER_RDMA_PORT' \
             ${SERVER_GID_ARGS[*]} -b '$SERVER_IP' -p '$TCP_PORT' \
             -c '$n' -t 60" >"$server_log" 2>&1 &
        server_pid=$!

        ready=0
        for attempt in $(seq 1 300); do
            if grep -q '^Listening on TCP ' "$server_log"; then
                ready=1
                break
            fi
            if ! kill -0 "$server_pid" 2>/dev/null; then
                cat "$server_log"
                wait "$server_pid"
                exit 1
            fi
            sleep 0.1
        done
        if (( ready == 0 )); then
            cat "$server_log"
            echo "服务端启动超时，n=$n repeat=$repeat" >&2
            exit 1
        fi

        if ! "$BIN" -d "$CLIENT_DEVICE" -i "$CLIENT_RDMA_PORT" \
            "${CLIENT_GID_ARGS[@]}" -p "$TCP_PORT" -c "$n" -t 60 \
            "$SERVER_IP" >"$client_log" 2>&1; then
            cat "$client_log" >&2
            exit 1
        fi
        wait "$server_pid"
        server_pid=
        grep -q '^Server TCP-coordinated RC QP results:' "$server_log"
        grep -q '^Client TCP-coordinated RC QP results:' "$client_log"
        printf '完成 n=%d repeat=%d\n' "$n" "$repeat"
    done
done
printf '双端日志目录 %s\n' "$OUT"
```

`-c 0` 执行空批次，跳过 QP 预热和 QP 操作，保留 TCP 同步与空循环
开销，逐连接平均值为零。`-c 1` 到 `-c 100` 先预热一对 QP，
双方完成预热销毁后再计量正式批次。

## 读取结果

成功时两端退出码为 0，并输出 `qp_conn N` 以及统计表。
表中各项单位均为微秒。

| 行 | 计时范围 |
| --- | --- |
| full connect | 本端开始创建本批 QP，到双方完成 RTS 并交换就绪消息 |
| create qp | 同步创建本批 QP |
| init qp | 本批 QP 转换至 INIT |
| exchange qp | 通过 TCP 交换并校验本批 QPN、PSN |
| rtr qp | 本批 QP 转换至 RTR |
| rts qp | 本批 QP 转换至 RTS |
| peer ready | 双端就绪消息交换 |
| destroy qp | 同步销毁本批 QP |

`total(us)` 是整批墙钟时间，`avg/conn` 为该值除以 N。
`us/conn`、`sum(us)`、`max(us)`、`min(us)` 来自逐条
verbs 调用样本。`full connect`、`exchange qp` 和 `peer ready`
只记录整批时间，四个样本列显示零。

绘制连接数曲线时，取客户端 `full connect` 行的 `total(us)`，
每个 N 汇总 5 次结果。N=0 单独标记为空批次。
TCP 管理连接、共享 PD/CQ 初始化、预热和销毁都在 `full connect`
计时之外。该工具验证 QP API 状态转换及双端就绪流程，数据收发验证
可使用仓库中的 `ibv_rc_pingpong`。

## 统一阶段样本

`cmtime_tcp` 与 CM 工具 `cmtime` 在正式结果表后输出 `timing_begin version=1`
及 `timing_end` 结果块。`stage_samples_ns` 保存逐次纳秒样本，
`stage_batch_ns` 保存整批窗口。元数据包括模式、端别、真实或模拟 QP 结果组、
连接数、共享接收队列设置与线程数。样本输出在测量结束后执行。

TCP 路径分别测量 INIT/RTR/RTS 属性准备及 `ibv_modify_qp`。
属性准备覆盖模板复制与连接参数填写，CM 对应阶段执行 `rdma_init_qp_attr`。
三个属性准备阶段在结构化结果中使用 `init_qp_attr`、`rtr_qp_attr`、`rts_qp_attr`。
原有 init/rtr/rts 行的阶段墙钟仍覆盖各自循环，含属性准备和统计操作。

两种模式都输出 `peer_ready` 和 `batch_ready`。
TCP 的 batch_ready 与原 full connect 同边界。
CM 的 batch_ready 从业务 QP 创建开始，到本端完成连接且最终 OOB CONNECT
确认结束。CM 客户端原 full connect 从 CM ID 创建开始，先于最终确认结束。
因此按统一起止点比较时选择 batch_ready，并独立分析寻址与路由解析。

CM 的 cm_connect 是包含内部操作的异步窗口，客户端在其中执行 RTR/RTS
属性准备、状态转换和 establish。服务端从 CONNECT_REQUEST 到 ESTABLISHED，
包含本端 QP 创建与配置。总窗口与子步骤分别记录，使用时按包含关系组织。
