# 阶段十　匹配、社交与经济服务

本文说明接入游戏怎样通过正式会话使用六项公共服务，怎样部署各服务的持久状态，以及在哪里查看业务完成结果。

## 启用与安装

使用 `POP_BUILD_SESSIONS=ON` 构建。沿用阶段六的 Auth、Gateway、按角色分片的 Player 和持有世界控制权的 Control。Platform 的公共业务 RPC 与 Auth 共享受信 Gateway 的监听地址，按服务使用独立队列。世界、角色、账号及 Broker 连接由部署提供。[会话装配](Phase6.md) · [资产与消息服务](Phase9.md)

在仓库根目录通过 MySQL 客户端执行下表的 `SOURCE` 脚本。已有阶段九数据库也需安装本版角色、资产和准入过程。它们继续使用库中原有的角色、席位、余额、流水和请求记录。部署时先更新数据库与服务进程，再开放新命令。

| 安装位置 | 顺序与用途 |
| --- | --- |
| 每个角色主写库 | 先执行 `storage/player.sql`、`storage/assets.sql`，再按所启用的服务执行 `storage/market_player.sql`、`storage/season_player.sql`。保存选角代次、参与方预留、转移流水及收件人领取授权。 |
| World 主写库 | 在阶段六集群与阶段九结算表的基础上执行 `storage/admission.sql`。启用社交、聊天和匹配时再执行 `storage/community.sql`，启用市场或赛季邮件时分别执行 `storage/market.sql`、`storage/season.sql`。 |

- **社交、聊天和匹配。** Platform 通过 `POP_DB_*` 访问 World 主写库。游戏在 `community_queue` 登记所需人数和已配置的目标 Space，可在 `community_eligible` 登记队列资格。Control 设置 `POP_COMMUNITY_MATCH=1`，在其当前控制任期内确认整组预约与释放。受限地图还按世界准入授权检查各成员。
- **市场。** 在 Platform 和承载角色分片的 GameWorker 设置 `POP_MARKET_ENABLED=1`。Platform 使用 `POP_DB_*`、`POP_WORLD`、`POP_ASSET_AMQP_URI` 和 `POP_ASSET_PLAYER_SHARDS` 推进交易决定。游戏通过 `market_policy` 登记可交易的物品、币种、数量与报价范围。GameWorker 使用阶段九的 `POP_ASSET_AMQP_URI`、`POP_WORLD`、`POP_PLAYER_MYSQL_*`、`POP_DB_*` 和角色分片路由设置。每个角色所属的 Worker 在本角色库执行资产事务，另需对 World 库的 `market_outbox` 有只读权限，以核实收到的决定。
- **赛季与邮件。** Platform 和角色 GameWorker 设置 `POP_SEASON_AMQP_URI`，共用 World 标识与一致的角色分片映射。角色 GameWorker 需有对 World 库 `season_event` 的读取权限以核对邮件投递。领奖需要 Player 资产写权，在该 Worker 上一并装配阶段九资产入口。排行榜使用 `POP_AUTH_REDIS_*` 配置访问 Redis Cluster。游戏服务在 Platform 的可选 `sessions.season_authority` 端点登记积分来源、上报积分、封榜、发信和撤销附件。此端点结构与 `sessions.listen` 一致，`tls.peer_name` 指定被授权的游戏服务身份。[游戏侧 RPC](../services/season/season_authority.proto)

## 客户端完成点

认证后发送 `SELECT_CHARACTER`。Player 核对账号与角色归属，Gateway 安装角色和会话代次，返回 `SESSION_RESULT`。此时角色可以组队、匹配和使用公共业务。首次进入场景后仍按入场回执和本人基线确认开放场景输入。首次入场前更换物理连接需重新认证并选角，已有 Avatar 通过重连接口恢复。[会话协议](../proto/realtime.proto)

| 操作 | 调用与结果 |
| --- | --- |
| 添加好友、队伍或公会邀请 | 通过 `PUBLIC_COMMAND` 发送 `community.Command`。关系、邀请及成员修改持久提交。修改重试使用原业务请求号。 |
| 在线频道 | 加入、发送、退出使用 `CHAT_COMMAND`。QUIC 客户端单独开启一条双向流，TCP/TLS 使用同一连接的聊天信封。主动推送使用 `CHAT_RESULT`，外层调用号为零。重连时重新加入频道，从加入时起接收新消息。在线订阅超过保留窗口或租期后，仍连接的客户端可收到标明组号的 `subscription_closed` 通知，再次加入即可恢复。 |
| 首次匹配入场 | 排队取得申请号，成员接受后查询预约进度。Control 为整组确认席位，角色再用同一组局的 `match_id` 向选定 Space 申请首次入场。仍持有未使用席位的成员可以取消预约，并查询释放结果。 |
| 排名与邮件 | 游戏为每个积分来源提供本季连续序号和最终位置。缺少记录时保持 `CLOSING`，收齐后按封存名次生成奖励邮件。同分共享名次，同名次按角色标识稳定展示。一个有奖名次可配置一种资产和数量，同名次的每名玩家各得一封奖励邮件。领取时保存请求号与授权号，Player 在角色分片一次性消费授权并入账。 |
| 市场 | 创建订单取得服务端订单号，待可用物品进入托管后挂牌。可堆叠物品跟踪托管批次，独立物品携带原实例标识和属性。买卖双方持久结算后才进入 `COMPLETED`。结果未知时按订单号或原创建请求号查询。 |

公共业务回执区分入队前拒绝、暂忙和结果未知。外层 `DONE` 表示域服务返回了结果，调用方读取对应的域状态来判断是否已入场、可领取或已成交。[公共信封](../proto/business.proto) · [社交、频道与匹配](../proto/community.proto) · [排行与邮件](../proto/season.proto) · [市场](../proto/market.proto)

## 功能验收

前三项联机用例从两个正式 Gateway 发起操作。交易恢复用例使用独立进程运行与正式服务相同的协调器和参与方代码。跨分片用例在同一 MySQL 实例上隔离角色库，通过 RabbitMQ 投递交易命令和回执。

| 用例 | 观察到的结果 |
| --- | --- |
| [SessionCommunity](../tests/community_client.py) | 两个账号分别经 QUIC 和 TCP/TLS 选角，加入以及退出公会后仍可在原队伍聊天。撤权和重连后能验证消息的接收边界。取消的组局号无法入场，重新预约后两个成员都取得权威席位。 |
| [SessionSeason](../tests/season_client.py) | 第二个来源补齐迟到积分后，角色 502 以 12 分封榜第一。删除 Redis 页后读回相同名次。重复领取 3 件奖励只产生一笔入账，先到的撤销会阻止迟到的授权安装。 |
| [SessionMarket](../tests/market_client.py) | 两个 Gateway 将买卖双方路由到不同 Player 实例和角色库。买家支付 7 单位货币购买 2 件物品。两库各有一条预留和一条交割流水，原订单号查到成交。 |
| [MarketRecovery](../tests/market_recovery.py) | 决定持久提交后只重启协调器，两个分片依据原订单各自完成结算。撤单退回预留数量，迟到的预留无法再次扣除。独立物品跨分片后保留原实例号与属性。 |

在仓库根目录运行以下命令，可在已构建的会话版本上重现四项验收。

```sh
ctest --test-dir build/linux-gcc -R '^(SessionCommunity|SessionSeason|SessionMarket|MarketRecovery)$' --output-on-failure
```
