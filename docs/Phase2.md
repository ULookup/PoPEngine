# 第二阶段 · 网络传输与进程通信

本方案说明四个进程怎样接入传输、一次输入何时算执行完成，以及怎样用隔离的协议驱动复现这些行为。设计依据是[架构第 7 节](Architecture.md#7-通信架构)和[TDD 第 5 节](TDD.md#5-通信与消息协议)。

## 从输入到权威回执

1. 协议驱动经 QUIC DATAGRAM 或 TCP/TLS 把完整控制状态和 `input_seq` 发给 Gateway。两种入口共用 Protobuf 信封和身份校验。隔离样例的目标 Space、实体、会话代次和 Worker 实例均由 Gateway 从预置绑定取得。
2. Gateway 为转发分配请求号，在有界表中保留原连接的回送句柄。已绑定的玩家操作必须携带本连接非零收件编号，校验后立即安排异步收件通知。网关不再按计时窗口覆盖待转发输入。每次发送的批次保留本次输入及承载代次，异步交给 mTLS 队列。由场景按绑定和模拟步决定同一步中的 `SUPERSEDED`。
3. Worker 检查本次启动的实例 ID、静态承载代次和截止时间，再通过 `GameWorker::postInput` 入队。网关收包时给输入 250 ms 有效期，内部消息携带 Unix 毫秒截止时间。Worker 在入口换算为本机单调时钟，剩余有效期最多 250 ms。跨主机部署需要对时。
4. Scene 在所属分片检查绑定与序号，采纳输入、推进该步并发布快照。随后回送 `APPLIED`、Space、序号及 `server_tick`。投递前满载返回 `BUSY`，错误归属返回 `STALE_ROUTE`。同连接尚未开始写出的相邻执行回执可以拼成一个写项，最多 64 条、4096 字节，各帧仍有独立长度前缀。套接字写完成才归还发送预算。连接中断时，Gateway 对已交给该连接且没有结果的输入或动作立即回送 `UNKNOWN`。连接仍在但等待时限用完时也返回 `UNKNOWN`。不得根据这一结果自动重放。

输入和执行回执走关键消息连接，已发布状态走另一条 mTLS 长连接。普通状态的隔离样例读取 Scene 已发布的 Tick、实体数和输入计数，向 QUIC 连接发送 DATAGRAM，向 TCP 连接发送可覆盖帧。实体基线、增量和可见性序号属于阶段 4。[实时消息定义](../proto/realtime.proto)

## 正式会话接入

启用会话服务并配置 Auth 与 Player 端点后，客户端经 HTTPS 登录，将取得的 32 字节票据原文放入 `BIND_CONNECTION`（11）。成功后，在同一连接发送 `ENTER_WORLD`（12）或 `RECONNECT`（13），携带稳定的请求号、角色和 Space。TCP/TLS 使用长度前缀，QUIC 使用客户端发起的可靠流。Gateway 在后台消费票据并请求 Player 接入，按返回的 Worker 实例和实时端点共享内网通道。[协议定义](../proto/realtime.proto)

`SESSION_RESULT`（14）可靠返回原请求号。认证成功表示本连接绑定到账号。入场或重连成功表示 Scene 已发布该实体绑定且 Gateway 已安装路由，此时返回角色、实体代次、会话代次与 Scene Tick。`SESSION_BUSY` 表示此次提交未获受理。`SESSION_RETRY` 和 `SESSION_UNKNOWN` 分别表示流程暂未就绪和结果未知。入场与重连重试须沿用原请求号和参数，票据消费失败或不确定时重新认证。

Gateway 以入场或重连的请求号作为首次 `REPLICA_BLOCK` 采样号，主动发送完整基线。客户端安装本人基线后通过 `REPLICA_POLL`（16）反馈实体、可见性序号和快照号，再用新的采样号读取更新。采样繁忙时客户端可发起下一次采样。Gateway 处理匹配本连接、本人实体代次及已发送基线的确认后开放 `PLAYER_INPUT`（15）。QUIC 的连续输入使用 DATAGRAM，TCP/TLS 的连续输入仍使用长度前缀。两者均以 `INPUT_RECEIPT` 返回实际执行结果。重连使用新的物理连接、票据和请求号，此连接重新建立基线。旧连接仍携带旧会话代次，Scene 会拒绝在新绑定发布后到达的旧输入。

原有编号 1 至 10 和字段编号继续生效。回环样例使用显式配置的身份和独立的观察者水位。[TCP/TLS 与 QUIC 入口](../engine/net/realtime_gateway.cc)

### 战斗动作与位姿校正

确认本人基线后，客户端通过 QUIC 可靠流或 TCP/TLS 发送 `PLAYER_ACTION`（17）。`action_id` 由本场规则包定义。选定实体时同时携带其生命周期代次，瞄准方向使用世界 XZ 分量。`request_id` 在发起角色的实体生命周期内递增，重连后沿用该水位。首次发出的请求可以用 Unix 毫秒指定有效期，零表示采用 Gateway 收齐请求后 250 ms 的默认上限。Gateway 取两者中较早的截止点，通过 mTLS 的 `ROUTED_ACTION`（18）投递，转发号与客户端动作号分别分配。

`ACTION_RECEIPT`（19）在可靠流上返回原动作号。`APPLIED` 表示 Scene 已提交施法并发布对应 Tick。弹体和延迟效果在各自生效步裁定。回执超时产生 `UNKNOWN`，客户端用原身份与动作参数重试。Scene 可在近期请求窗口内返回原结果与原 Tick，即使重试到达时首次请求的有效期已过。超出保留窗口的旧号返回 `STALE`。首次受理前已到期的请求返回 `EXPIRED`。[战斗时序](TDD.md#同场技能阻挡与弹道)

完整基线和增量均携带当前绝对生命值，本人块还携带临时资源和最后已处理的连续输入序号 `last_input_seq`。接收器按该水位丢弃已处理输入，再从权威位置重演剩余输入。远端插值使用两份已安装位姿的 `pose_tick`。重发尚未确认的完整基线时，该字段保留基线生成步，`server_tick` 仍记录本次观察采样步。旧接收器可忽略新增字段。集群升级期间应先部署支持这些消息的 Gateway 和候选 Worker，再开放离散动作。[实时消息字段](../proto/realtime.proto)

## 连接、预算与配置

每个 TCP 帧以四字节网络序长度开头，长度仅计信封，取值为 1 至 65536 字节。QUIC 使用 ALPN `pop-rt-1`，数据报发送上限取 1000 字节与 MsQuic 协商上限的较小值。握手后，双方各可打开一条单向可靠流。客户端发起的流向 Gateway 发送可靠请求，Gateway 发起的流向客户端发送执行回执和可靠复制块。两个方向沿用 TCP 的四字节前缀与信封长度上限，单条流可依次发送多帧。两类 QUIC 通道共用本连接的观察者状态。连续输入经 DATAGRAM 提交，在可靠流上提交会收到拒绝回执。协议驱动遇到未协商 DATAGRAM 的连接时，经 TCP/TLS 兼容入口提交同一输入。

进程配置的 `network` 段按角色装配。端点写作 `{host, port}`，证书字段均填写 PEM 文件路径。内部 TLS 的 `peer_name` 是期望出现在对端证书 SAN 中的服务身份。

| 角色 | 配置 | 启动结果 |
| --- | --- | --- |
| Gateway | `ingress`、`scene`、`public_tls`、`tls` | 同一端口监听 UDP 和 TCP，使用网关证书拨号到 Worker。 |
| GameWorker | `scene`、`tls` | 监听内部实时通道，要求已验证的网关证书。 |
| Platform | `http` | Boost.Beast 提供 `GET /healthz`，由 Nginx 终止 HTTPS 并转发。 |
| Control | `rpc`、`tls` | gRPC C++ 提供 `WorldCoordinator` 的标准 Health Check 和 Watch，校验调用方证书。 |

可选的 `network.limits` 包含 `max_connections`、`queue_entries`、`queue_bytes` 和 `timeout_ms`。默认分别为 64、64、262144 字节和 3000 ms。TLS 的在途写占用发送预算。普通状态可按键替换，可靠回执积压超限时关闭该连接，出站内网拨号失败后按带抖动的退避重连。gRPC 使用自身的运行时，限制每连接并发流数和整个服务的内存预算。

隔离用例为每次运行生成临时 CA、不同角色的证书和 32 字节随机凭据。只有显式装配 `isolated_fixture` 的回环配置才提供样例身份。用例从 Worker 的就绪日志取得本次实例 ID，再启动 Gateway。旧 YAML 可继续空载启动；账号登录和正式玩家会话按计划在阶段 6 接入。[可运行的配置样例](../tests/realtime_integration.py) · [Nginx 模板](../tests/fixtures/network/platform.conf.in)

## 本地验收

按 [README](../README.md#构建) 构建后运行以下命令。实时用例打印输入序号、目标 Space 和实际提交 Tick，具体 Tick 随进程启动时刻变化。

```bash
ctest --preset linux-gcc -R '^(TransportQueue|InputBatching|RealtimeIngress|PlatformHttpsHealth|ControlRpcDeadline)$' -V
```

HTTP 用例启动真实 Nginx 和 Platform；机器上缺少 Nginx 时，CTest 将该项显示为跳过。RPC 用例在同一 HTTP/2 连接上限制并发数，观察 Watch 到期或取消后新的 Check 能取得服务结果。上述用例覆盖本地回环行为，公网时延、跨机故障和玩家容量有各自的后续验收。

2026-11-24 的 Ubuntu 22.04 回环验收使用 MsQuic 2.4.8、Boost 1.74、OpenSSL 3.0、Protobuf 3.12、gRPC 1.30 和 Nginx 1.18。四个正式角色均完成构建，12 项 CTest 全部通过。一次记录中，Space 101 的 TCP/TLS 输入序号 1 在 Tick 4 提交，QUIC 输入序号 2 在 Tick 7 提交。

2026-11-27 使用 vcpkg 基线中的 Boost 1.92、OpenSSL 3.6.5、Protobuf 36.2 和 gRPC 1.84 编译了同样的四个进程。Linux 链接配置将应用静态 OpenSSL 的符号保留在可执行文件内部，MsQuic 共享库使用其配套的系统 libcrypto。12 项 CTest 全部通过，Space 101 的 TCP/TLS 和 QUIC 输入分别在 Tick 5 和 Tick 9 提交。此次复用了中断前的 vcpkg 构建目录，并从该目录补编了项目实际使用的 gRPC C++ 库和代码生成器；完整依赖包的从零安装未复验。
