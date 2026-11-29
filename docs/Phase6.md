# 第六阶段 · 账号会话与场景接入

本文说明游戏项目如何配置正式登录、角色选取与入场，以及客户端根据哪些回执开放控制或恢复原流程。

## 一次入场的完成点

1. 客户端经 Nginx HTTPS 向 `POST /auth/ticket` 提交 `application/x-www-form-urlencoded` 表单，字段为十进制 `account_id` 和 `password`。Platform 在独立、有界的认证线程校验 Argon2id，成功返回带 `Cache-Control: no-store` 的 JSON。将 `ticket` 中的 64 个十六进制字符还原为 32 个字节，再通过 Gateway 可靠通道发送 `BIND_CONNECTION`。票据有效期为 60 秒。
2. Gateway 经 mTLS 调用 Auth。Auth 在 Redis 主节点取走票据并在账号主写库插入唯一摘要。账号库确认提交后，Gateway 将账号绑定到本条物理连接。若 Redis 切主后旧值重现，主库唯一约束会拒绝第二次消费。截止时间按原签发时间核对。认证结果未知时应重新认证。
3. `ENTER_WORLD` 携带角色、目标 Space 和客户端预先保存的 `request_id`。Player 核对账号域角色目录及角色分片归属。Control 在有效任期内按世界分片的实际归属、准入配置和容量预约席位。Player 通过 etcd 找到权威 Scene 并投递绑定。Scene 在 Tick 内发布角色位姿与观察者快照，随后确认绑定，Control 和 Player 再分别记录完成。席位、会话和请求进度按原请求继续推进。
4. Gateway 安装当前 Worker 实时路由并发送 `SESSION_READY`。此回执含实体标识、生命周期、会话代次和 Scene 确认时的已发布 Tick。首次完整基线通过可靠通道发送，`query_id` 与入场请求号相同。客户端安装本人基线后以 `REPLICA_POLL` 确认对应实体、可见代次和快照号。Gateway 采纳该确认后允许 `PLAYER_INPUT`。若初次采样暂时繁忙或缺失，客户端可以用新的查询号再次采样。QUIC 连续输入走 DATAGRAM，TCP/TLS 使用同一应用消息。
5. 新连接重新认证，用新请求号发送 `RECONNECT`。Player 为原角色分配新会话代次，原席位及当前位姿继续使用。Scene 发布新绑定后，来自旧代次的输入会被拒绝。新连接重新安装并确认完整基线，输入序号可从 1 开始。[公网消息定义](../proto/realtime.proto) · [传输约定](Phase2.md)

提交结果为 `SESSION_UNKNOWN` 或 `SESSION_RETRY` 时，同一连接使用原请求号和原参数重试入场。`SESSION_BUSY` 表示本次申请尚未受理。同一请求号换角色所属流程参数、物理连接或接入方式会触发幂等校验。连接丢失后，新连接通过重连入口恢复角色的最新进度。测试用的预置凭据只在独立的回环配置中启用。

## 接入现有部署

用 `-DPOP_BUILD_SESSIONS=ON` 配置 CMake，这也启用阶段五的集群构建。除阶段五 SDK，还需要 libargon2、redis-plus-plus 和 hiredis 的开发文件。以下命令分别在账号、角色和已安装阶段五表的世界分片主写端运行，工作目录为仓库根目录。

| 数据域 | 安装命令（mysql 客户端） | 游戏项目提供的输入 |
| --- | --- | --- |
| 账号 | `SOURCE storage/auth.sql` | `account` 存放账号与带盐的 Argon2id 编码；`account_character` 登记角色目录。 |
| 角色 | `SOURCE storage/player.sql` | 在所属分片的 `player_character` 登记同一角色的账号归属。会话请求及代次由 Player 维护。 |
| 世界 | `SOURCE storage/admission.sql` | 给已放置 Space 配置 `admission_space` 的席位数与合法出生坐标。需单独授权的场设置 `require_grant=TRUE`，由游戏项目在 `admission_grant` 登记获准首次入场的角色。 |

本阶段使用角色 ID 作为玩家实体 ID。游戏项目为同一地图的预置实体分配独立编号。若编号冲突，Scene 拒绝绑定，Control 归还首次入场的预约容量。已在场角色重连复用原席位和当前位置。

Platform 使用 `POP_AUTH_MYSQL_` 前缀，Player 读取账号目录并使用 `POP_PLAYER_MYSQL_` 访问角色分片。两个前缀后均支持 `HOST`、`PORT`、`DATABASE`、`USER`、`PASSWORD`、`CA` 和 `GROUP_REPLICATION`；主写端口默认 3306。Platform 从 `POP_AUTH_REDIS_HOST`、`PORT`、`USER`、`PASSWORD`（均使用 `POP_AUTH_REDIS_` 前缀）连接登记票据的 Redis Cluster，`POP_AUTH_REGION` 标识签发地域。正式实例应从部署密钥注入凭据。Control 与节点代理沿用阶段五的 `POP_DB_*`、`POP_ETCD_*` 和 `POP_WORLD`。生产数据库切主需要已经配置一致提交保证的主写集群。[阶段五部署说明](Phase5.md)

在角色 YAML 顶层添加 `sessions`。每个 RPC 端点的字段为 `host`、`port` 和 `tls`，其中 `tls` 包含 `ca`、`certificate`、`key`、`peer_name`。部署方应使以下可信方向与证书 SAN 一致。

| 进程 | sessions 字段 | 授权方向 |
| --- | --- | --- |
| Platform | `listen` | Auth 接受 Gateway；`network.http` 继续提供原 Beast HTTP 端点。 |
| Gateway | `auth`、`players` | Gateway 调 Auth 或 Player。Player 端点有固定顺序，按角色 ID 对端点数取余选择分片。改变分片清单应与角色数据放置一起实施。实时地址按被授权的 Space 归属取得。 |
| GameWorker | `listen`、`attach_listen`、`control`、`attach_tls` | Player 接受 Gateway，调用 Control 和所属 Scene；实体绑定监听器仅授权 Player 身份。`attach_tls` 为拨号凭据，目标地址来自 Worker 注册。 |
| Control | `listen` | 世界席位接口仅接受 Player。使用阶段五协调器启动，让实例 UUID、etcd 候选与数据库控制任期一致。 |

用节点代理启动承载场景的 Worker 时，额外传入 `--scene-endpoint HOST:PORT` 和 `--attach-endpoint HOST:PORT`，分别登记 Gateway 的实时输入/复制入口和 Player 的绑定 RPC 入口。所有候选接管 Worker 升级后开放动态角色入场。[检查点兼容边界](Phase5.md#场景与规则的恢复边界)

Nginx 的 `http` 块配置指向 Platform 内网地址的 `upstream pop_platform`，并按部署预算定义限流区，例如 `limit_req_zone $binary_remote_addr zone=pop_auth:1m rate=10r/s;`。在对应的 HTTPS `server` 中包含 [auth.conf](../deploy/nginx/auth.conf)。隔离用例中的角色配置、临时证书和启动顺序可作本地接入示例。[正式双客户端验收](../tests/session_admission.py)

## 联机验收

在 Linux 上准备阶段五的 Docker Compose 环境、Nginx 与同一版本工具链，在仓库根目录执行。

```bash
cmake --preset linux-gcc -DPOP_BUILD_SESSIONS=ON -DBUILD_TESTING=ON
cmake --build --preset linux-gcc
ctest --preset linux-gcc -R '^SessionAdmission$' --output-on-failure
```

驱动使用独立 MySQL、三主 Redis Cluster、etcd、两个 GameWorker 和两个 Gateway。两个客户端分别经 QUIC 与 TCP/TLS 在 Space 101 取得实体 501、502，彼此安装基线后移动。角色 501 改用另一个 Gateway 重连，会话代次从 1 推进至 2，权威 Scene 对旧连接的输入返回 `STALE`，数据库保留两个有效席位。票据切主边界通过恢复未过期旧键来注入，Redis 的实际主从选举及数据库多数派故障属于部署验证。[联机用例](../tests/session_admission.py) · [隔离依赖](../tests/session_dependencies.py) · [票据重放检查](../tests/session_ticket_check.py)
