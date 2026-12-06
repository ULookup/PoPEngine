# 阶段九　角色资产与场内结算

本文说明如何启用购买、持久奖励与道具效果，区分角色事务、世界决定及权威场景的完成点。

## 安装与装配

使用 `POP_BUILD_SESSIONS=ON` 构建四个进程。经济模块使用项目已有的 ODB/MySQL、AMQP-CPP 与 libev SDK。先安装阶段六的账号、角色和世界库，在仓库根目录用 MySQL 客户端连接角色主写库执行 `SOURCE storage/assets.sql`，连接世界主写库执行 `SOURCE storage/settlement.sql`。这两个入口分别安装所在分片的 Outbox 和 Inbox。商品、价格、货币、物品及初始资产由接入游戏登记。[基础安装](Phase6.md) · [角色资产](../storage/assets.sql) · [世界结算](../storage/settlement.sql)

GameWorker 按部署注入 `POP_ASSET_AMQP_URI`、`POP_WORLD`、角色主写连接 `POP_PLAYER_MYSQL_*` 和世界主写连接 `POP_DB_*`。多角色分片须让 `POP_ASSET_PLAYER_SHARDS` 与 Gateway 角色路由端点数一致，并为各实例提供与数据库对应的 `POP_ASSET_PLAYER_SHARD`，序号从零起。单分片默认总数为一、序号为零。部署负责提供 Broker 凭据及各域数据库权限。[消息泵](../services/assets/delivery.cc)

有持久战斗的地图在已取得世界归属的 Worker 上显式配置 `scene.economy`。预置实体的 `reward.item`、`reward.quantity` 指定这次出生的持久奖励，`economy.item_health` 按道具标识配置每份道具的生命变化量。省略经济配置的地图可继续运行普通战斗。地图两端须装配相同的经济配置及规则制品。经济地图使用私有检查点 Schema 3，保存致死待结算状态、道具屏障与已安装的效果序号。已有仅移动和普通战斗地图分别使用 Schema 1、2。启用经济地图前先升级 Gateway、Player 和全部候选承载 Worker，为新的经济地图生成与其配置匹配的检查点。[地图装配](../engine/scene/map_config.h) · [检查点](../engine/scene/space_checkpoint.proto)

游戏在战斗 Lua 规则中可调用 `ctx.reward_to(entity_id, generation)` 选择一名受益角色。实体及生命周期以字符串传入，匹配当前可信玩家绑定时返回真。游戏可以选择施法者、其他已绑定玩家，也可以不指定受益人。弹体及待结算的致死效果保留原选择。没有受益人的致死仍提交该次死亡，世界分片只为有受益人的死亡写入奖励 Outbox。[Lua 战斗接口](../engine/script/space_rules.cc) · [结算用例](../tests/combat_scene_test.cc)

## 调用与恢复

| 业务 | 谁确认完成 | 断线或超时后的行为 |
| --- | --- | --- |
| 购买 | 角色事务一次性提交请求映射、余额、物品、流水、结果及 Outbox。 | 首次发送前由客户端保存请求号。重连后用原号查询或重发。同号改变参数返回冲突，另一次购买使用新号。 |
| 具有持久奖励的 NPC 被击杀 | Scene 标记待结算，世界分片按该次持久出生提交唯一死亡决定与奖励事件，随后 Scene 确认死亡。角色分片消费事件后奖励到账。 | 世界与角色按原操作恢复。Broker 中断期间已提交的奖励留在 Outbox，同场其他实体继续行动。 |
| 使用道具 | Player 先持久扣除。Scene 在目标生命周期上提议生效或取消，世界库记录互斥决定。生效时 Scene 安装绝对结果；取消时角色分片在收到确定事实后补偿一次。 | `ITEM_USE_QUERY` 可查原扣除及持久进度。等待提交结果期间保持原操作；已提交的绝对生命值可以从检查点水位重放。 |

网络回调与 Scene Tick 只投递有界任务。角色写事务同时核对账号、会话及 Player 持有者实例与代次。首次授权入场时初始化角色守卫，后续重连沿用已登记的持有者。更换持有者需要完成持久交接，实例重启身份和角色控制会话分别处理。世界决定在同一事务核对 Space 的承载实例与代次。发布者收到 Broker 确认后推进 Outbox，接收域提交 Inbox 和业务效果后确认投递。[角色入口](../engine/session/endpoints.cc) · [持久效果](../engine/scene/combat_economy.cc) · [恢复读取](../engine/session/economy.cc)

## 验收入口

`SessionAssets` 用两个正式 Gateway 重现购买回包未被客户端读取、客户端重启、同号冲突、消耗品生效和补偿，以及停启 Broker 后的奖励入账。`AssetFencing` 覆盖角色写权与分片事件重投。开发环境采用隔离主库与 Broker，生产数据库多数派下的稳态资产时延按容量计划另行核定。[联机用例](../tests/asset_client.py) · [事务和重投用例](../tests/asset_fencing.py)

本轮联机测试中，首次购买后货币余额从 50 变为 36，背包新增 4 件。编排器确认主库已提交后关闭原客户端进程。新的客户端从磁盘读取首次请求号，通过第二个网关查回了主库登记的同一交易号。同号重试返回原交易号和余额，再用新号购买后，余额变为 22。道具使用将生命从 90 恢复至 97，另一笔确定取消的扣除补回 1 件。Broker 停机期间世界分片确认 NPC 死亡，同场角色仍可执行动作。Broker 恢复后，角色分片登记一条奖励流水，数量为 3。[双网关用例](../tests/asset_client.py)
