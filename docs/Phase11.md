# 阶段十一　带业务状态的交接与恢复

本计划面向上线前的服务端开发。一次交付以持久业务结果、权威执行位置和网关回执为验收依据。使用同版服务进程和无界面协议驱动，正式客户端开发、历史版本混跑、性能与容量签认另行安排。

| 顺序 | 开发内容 | 完成条件 |
| --- | --- | --- |
| 1 | 恢复已入场的玩家。目标 Worker 在只读准备结束后，根据世界库席位合入检查点后的成员和会话代次，再开放 Tick。 | 源进程退出后，从旧检查点接管。先重连的玩家能看到另一位尚未重连的队友。旧路由不能移动角色，已提交购买按原号可查。 |
| 2 | 交接 Player 写权。控制方在角色主写库校验本分片任期、原持有者与代次，以交接号串行提交。网关路由到新 Player。 | 无需换图，旧实例再写被拒，提交前后的购买各有唯一流水。同一交接可按原号重试并查询终态，原实例退出后仍能访问角色资产。 |
| 3 | 同一 World 内显式换图。预约目标席位，在源场安全点冻结该 Avatar，隔离在途战斗，再提交世界归属、激活目标并重建观察。 | 角色保留长期身份和资产。只有 Avatar 的地图归属代次推进。超时重试、目标满员和整场搬迁并发时均能定位到唯一归属。 |
| 4 | 用业务数据验收发布与灾备。在同一执行分片只更新指定场的规则，预热新 Worker 并排空旧 Worker，用一致备份和连续日志恢复真实资产操作。 | 查到原发布号和原交易号。恢复边界前的一笔购买生效一次，边界后的购买不出现。另在三成员 MySQL 环境分别核对单成员退出与多数派丢失时的写入行为。 |
| 5 | 交付客户端接口说明。逐项核对公网信封、通道、业务前置条件、持久请求号、推送与重连。 | 用协议定义即可从取票走到入场和本人基线确认，能解释动作、购买、聊天、匹配、邮件和市场的应答。 |

其中 1、2、4 可以独立验证。整场交接、Player 交接和单人换图分别跟踪自己的代次与交接号。游戏内容由接入项目提供。服务端验收不以渲染结果或压测人数计数。[迁移契约](TDD.md#9-所有权与迁移) · [总体阶段目标](../DevelopPlan.md)

## 游戏服务发起换图

在 Control 的 `sessions.map_authority` 配置独立的内网监听端口。沿用会话 RPC 的 `host`、`port` 和 `tls.{ca,certificate,key,peer_name}`，只授权配置的游戏服务身份。调用方使用 `pop.session.MapAuthority` 的 gRPC 客户端并校验 Control 的证书。目标场须已放置，具备有效出生点和可用席位。开启 `require_grant` 的目标场还需具有该角色的准入授权。[内部 Protobuf](../engine/session/session_rpc.proto) · [会话部署配置](Phase6.md#接入现有部署)

例如，角色 501 第一次从场 101 转往 102，游戏服务先保存以下申请，再调用 `RequestMove`。首次入场的 `avatar_owner_epoch` 为 1，下一次使用上次成功交接返回的值。申请号支持 1 至 96 位 ASCII 字母、数字、点、下划线和连字符。

```protobuf
transfer_id: "world1-501-001"
character: 501
source_space: 101
target_space: 102
avatar_owner_epoch: 1
```

GM 通过相同的游戏授权入口操作。游戏服务核验操作者后，在请求中成对填写 `operator_id`（至多 96 个 ASCII 字母、数字或 `_.@-`）和 `audit_reason`（至多 256 个 UTF-8 字节）。世界分片在首次受理时一并保存角色、原申请号和审计字段，后续状态更新沿用该记录。自动换图省略这两个字段。

| QueryMove 返回的 state | 游戏服务如何处理 |
| --- | --- |
| REQUESTED | 已持久登记申请。用原 transfer_id 查询。 |
| PREPARING / COPYING | 正在核验目标、保留席位或从源场导出状态。等待终态。 |
| COMMITTED | 世界分片已提交新归属，协调器按原号继续目标激活。此时仍等待。 |
| ACTIVATED | 保存结果中的目标场和新归属代次。游戏服务通过自己的游戏通知或恢复接口把目标场告诉客户端，客户端重新取票并发 RECONNECT。 |
| CANCELLED | 这次申请结束，归属仍在源场。`reason` 给出原因。游戏条件改变后，可按当前代次另起一次申请。 |

RESOURCE_EXHAUSTED 表示受理预算不足，可稍后用原号重试。请求超时或返回 UNAVAILABLE 后，调用 `QueryMove(MapOperation{transfer_id})`。NOT_FOUND 表示当前未查到登记，重发时沿用原号和原参数。同号异参返回 ALREADY_EXISTS。游戏服务需将目标场告知离线后再登录的玩家。客户端的会话恢复时序见[客户端接口文档](ClientAPI.md#游戏授权换图)。

源地图的版本化规则包在 `combat` 中按需设置 `transfer_health`、`transfer_resource`、`transfer_cooldowns` 和 `transfer_dodge`。默认均为 false。冷却和闪避携带剩余 Tick，目标场从本地 Tick 继续计时。具有战斗模块的目标场安装所选字段，其余临时属性取目标默认值。纯移动地图仅沿用动作防重水位。源地图中的在途攻击和移动意图在迁出时结束。框架单角色快照上限为 4096 字节。[规则字段](../engine/script/rule_config.proto) · [快照结构](../engine/scene/space_checkpoint.proto)

例如，源场的规则在现有 `combat` 配置内设置 `transfer_health: true`，目标场将以源场生命值恢复，未选择的临时资源从目标场初始值开始。实现新的场景模拟模块时，`SpaceSimulation::depart` 在源场安全点导出，`importAvatar` 在目标绑定完成后恢复。此处的 `AvatarCarry` 与客户端收到的可见性基线分别由控制面和 Gateway 使用。[模拟模块接口](../engine/scene/space_simulation.h)

## 运行与交接查询

在新世界分片安装 `storage/cluster.sql`、`storage/admission.sql`，启用经济效果时再安装 `storage/settlement.sql`。每个角色分片安装 `storage/player.sql`，按需安装 `storage/assets.sql`。为 Worker 节点代理提供 `--player-endpoint HOST:PORT` 以登记可承载该角色分片的 Player RPC，并让角色分片总数、实例分片序号和实际数据库一致。Control 对单角色分片使用 `POP_PLAYER_MYSQL_*`，多分片使用 `POP_PLAYER_<分片序号>_MYSQL_*` 和 `POP_ASSET_PLAYER_SHARDS`。Group Replication 部署在相应连接前缀启用 `GROUP_REPLICATION=1`，指向当前可写主节点。[角色分片装配](Phase9.md#安装与装配)

滚动更新时，节点代理的 Player 端口与角色库映射在新进程就绪时登记。`evacuate-players <源实例> <目标实例>` 在角色分片先封闭源实例的首次持有与迁入，再分批交接已有角色。重复调用直到 `moved=0`。Helm 的 `workerPlayerPort`、`workerAttachPort` 应对应 Worker 配置的两个会话监听端口。滚动脚本在删除 Pod 前等待角色与整场交接完成。[滚动更新脚本](../deploy/roll_workers.py)

以下命令通过 Control 的本地管理套接字运行。实例参数取自实际节点注册。

```bash
python3 tools/space_manager.py move-player 501 "$SOURCE_WORKER" 1 "$TARGET_WORKER" player-501-01
python3 tools/space_manager.py player-transfer 501 player-501-01
python3 tools/space_manager.py move 101 "$TARGET_WORKER" space-101-01
python3 tools/space_manager.py transfer space-101-01
python3 tools/space_manager.py clean space-101-01
```

Player 写权转移时，角色分片在同一事务中锁定控制守卫和角色守卫，记录原实例、目标实例与新代次。旧持有者的新资产写被拒绝。整场接管从已验证的快照恢复，再合入世界分片中已占用的席位、当前会话和已迁入成员的交接状态。节点代理的退出证明或源场的冻结确认是接管前提。运维在源退出且后继保存了晚于切换步的新检查点后调用 `clean`。原交接号和证据保留可查。数据库备份及对象留存由部署方管理。[控制编排](../tools/space_manager.py) · [世界归属事务](../storage/procedures/pop_cluster_command.sql)

## 验收入口

```bash
cmake --build build/linux-gcc --target game_worker gateway platform control cluster_worker cluster_store scene_fixtures map_authority_driver
ctest --test-dir build/linux-gcc -R '^SessionRecovery$' --output-on-failure
python3 -B tests/recovery_drill.py
python3 -B tests/quorum_recovery.py
```

两项数据库演练创建独立的 Docker 网络和临时 MySQL 实例，演练结束后回收。备份演练用一致快照和 binlog 恢复至购买 701 已提交、购买 702 尚未提交的边界。三成员单主 Group Replication 演练强制退出主节点，再退出一个成员，分别核对已确认资产和新写保护。[按提交点恢复](../tests/recovery_drill.py) · [三成员故障演练](../tests/quorum_recovery.py)

## 本次验证记录

2026-12-10，在 Linux 上编译了 Gateway、GameWorker、Platform、Control，以及管理工具和无界面协议驱动。下表列出本轮观察到的服务端行为。

| 场景 | 观察结果 |
| --- | --- |
| 计划搬迁与故障接管 | 在角色已入场时，两台 Worker 完成整场往返搬迁。随后终止源进程，从最近成功检查点接管，最后一轮实际恢复到 Tick 171。先重连的 501 收到检查点后才入场、此时仍离线的角色 502 的完整基线，原购买 701 可查。后继保存新检查点后，原交接号可查到 CLEANED。 |
| Player 写权与排空 | 原物理连接在新持有者上完成第二笔购买。排空迁出了剩余角色，再次排空得到零。关闭原 Player 后仍查回原交易。旧持有者被角色库拒绝。 |
| 游戏授权换图与发布 | 同一执行分片只给目标场发布配置 71，同号重试返回原发布结果。错误证书、缺少入场授权、目标席位已满以及重复使用交接号修改参数均受到拒绝。成功时队友继续行动，旧图指令失效，重连目标的生命为 90、资源为 100。操作者与原因随原交接号保存。 |
| 资产、公共业务和灾备 | 会话、购买、道具、社交匹配、排行邮件与跨分片市场的相关联机用例通过。道具扣除后往返同一地图，旧效果被取消，只补偿一次。三成员 MySQL 演练保住已确认交易，多数派丢失后拒绝新的资产和所有权写入。一致备份与连续日志恢复到购买 701，排除了后续的 702。 |

联机验证使用本机隔离进程、Docker 服务以及正式 Gateway 协议。另用 Helm 渲染核对了启用会话时的节点启动参数。实际 Kubernetes Pod 滚动、多宿主机故障域以及 5000 人单场和百万在线容量仍待部署环境验收。[联机驱动](../tests/session_recovery.py) · [角色写入和补偿](../tests/asset_fencing.py) · [总体计划](../DevelopPlan.md)
