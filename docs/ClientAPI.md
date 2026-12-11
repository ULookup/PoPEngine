# 客户端接入接口

本文供接入游戏的客户端开发者实现登录、入场、战斗、资产和公共业务。部署方提供 HTTPS 地址、Gateway 主机和端口、受信任证书以及游戏资源。角色、地图、技能、商品、匹配队列和赛季 ID 由游戏提供。各消息的权威字段号及枚举见 [realtime.proto](../proto/realtime.proto) 和 [business.proto](../proto/business.proto)。

## 从登录到首个可操作画面

1. 向 `POST /auth/ticket` 提交 `Content-Type: application/x-www-form-urlencoded`，正文形如 `account_id=11&password=...`，口令按表单编码。HTTP 200 返回 `{"ticket":"<64 个十六进制字符>"}`。400 表示表单错误，401 表示凭据未通过，415 表示媒体类型错误。临时不可用时稍后再申请。票据有效期为 60 秒，每张只可消费一次。
2. 建立一条到 Gateway 的 QUIC 或 TCP/TLS 连接，验证服务端证书。把票据解码为 32 字节，以可靠消息 `BIND_CONNECTION / BindConnection` 发送非零 `request_id` 和 `ticket`，等待同号 `SESSION_RESULT / SessionResult` 的 `SESSION_READY`。消费结果未知时重新取票。
3. 以 `SELECT_CHARACTER / SelectCharacter` 传 `request_id, character_id`。收到 READY、角色号和 `session_epoch` 后，可调用社交、聊天、匹配、排行榜、邮件和市场。角色进入地图前即可组队。
4. 以 `ENTER_WORLD / EnterWorld` 传 `request_id, character_id, space_id`。普通入场省略 `match_id`，匹配入场使用整组预约的 `match_id` 和目标场。READY 回送 `entity_id, entity_generation, session_epoch, space_id, server_tick`。这是 Scene 已发布绑定且 Gateway 已安装路由的完成点。
5. 接收网关随入场发来的 `REPLICA_BLOCK / ReplicaBlock`，初次查询号和入场请求号相同。安装本人完整基线，可靠发送 `REPLICA_POLL / ReplicaPoll` 确认，再提交角色输入。确认携带新的非零 `query_id`，以及每块的 `entity_id, visibility_seq, snapshot_id`。可以同时设置 `subscribe=true` 开启主动复制。

例如，角色 501 的入场请求号是 21，本人基线返回可见序号 1、快照号 8。下一条轮询的文本表示如下。线上传输使用二进制 Protobuf。

```protobuf
query_id: 22
feedback { entity_id: 501 visibility_seq: 1 snapshot_id: 8 }
subscribe: true
```

**断线恢复。** 新连接重新取票并绑定账号，发送 `RECONNECT`，载荷仍为 `EnterWorld`，提供角色号、当前场景和本次重连的新请求号。获得 READY 后丢弃旧连接的复制水位，安装和确认新基线，重新订阅频道。未入场时断线，重新选角。对同一物理连接上结果未知的接入申请，使用原请求号与原参数。新物理连接使用新的重连请求号，经济操作仍使用首次保存的业务号。[正式会话验收](../tests/session_admission.py)

## 游戏授权换图

游戏服务完成交接后，通过游戏自己的通知或恢复流程告诉客户端目标 `space_id`。断线期间也可能发生换图，重新登录时从游戏服务取回当前目标。框架的公网入口复用下列会话消息。[游戏服务的换图接口与进度](Phase11.md#游戏服务发起换图)

1. 收到目标场（例如 102）后停止投递源图输入和动作。建立新的 Gateway 连接，重新取票并发送 `BIND_CONNECTION`。
2. 取票绑定成功后，可靠发送 `RECONNECT`，载荷为 `EnterWorld{request_id:61, character_id:501, space_id:102}`。其中 61 是新的会话请求号，`match_id` 为零。交接号由游戏服务持有。
3. 按 `SESSION_RESULT.request_id` 关联本次请求。收到 `SESSION_READY` 并核对角色和 Space 后，清空旧图的可见集、基线与输入水位，安装目标场本人基线并发送确认。若首批基线未到，可以用新 `query_id` 再发 `REPLICA_POLL`。
4. 连续输入在新绑定内可从 1 开始。离散动作继续分配递增的动作号，旧图尚未确认的技能留在旧图。临时生命、资源、冷却和闪避由接入游戏配置，界面按目标场的权威状态更新。已发起的购买或消耗继续按角色和原请求号查询。

同一连接的入场或重连返回 `SESSION_RETRY`、`SESSION_UNKNOWN` 时，用原号、原参数重试。`SESSION_BUSY` 表示当次未受理，可退避后再发。`SESSION_REJECTED` 是确定拒绝，应核对角色、游戏授权和目标场。普通整场换 Worker 仍使用原 `space_id` 重连。Player 业务承载变化由 Gateway 重新解析，客户端可沿用原连接和经济请求号。[联机验收](../tests/session_recovery.py)

## 实时线路

所有实时消息都装入 `pop.wire.Envelope`，设置 `protocol_id=1`、`message_type`、序列化后的 `payload` 和与其字节数相等的 `payload_length`。整份信封最多 65536 字节。TCP/TLS 和 QUIC 流均在信封前加四字节无符号大端长度，长度只含信封。一次读可能取得半帧或多帧。一个 QUIC 数据报承载一份信封。QUIC 的 ALPN 为 `pop-rt-1`。数据报整帧上限取 1000 字节与握手协商上限中的较小值。若未协商 DATAGRAM，可使用 TCP/TLS 入口传输连续输入。[帧定义](../proto/realtime.proto) · [通道实现](../engine/net/quic_transport.cc)

| 通道 | 客户端的收发方式 |
| --- | --- |
| QUIC 普通可靠消息 | 客户端开单向上行流，接收服务端的单向下行流。登录、接入、动作、资产和公共业务走可靠流。 |
| QUIC 连续输入和状态 | 连续输入走数据报。接收端同时处理可靠流和数据报上的复制块。完整基线、移除以及来袭预警需要可靠送达。 |
| QUIC 在线聊天 | 客户端单独开一条双向流，使用 CHAT_COMMAND 和 CHAT_RESULT。 |
| TCP/TLS | 同一可靠连接承载全部信封，按消息类型和关联号分发回执、复制和推送。 |

角色、请求、Tick 和复制水位等 `uint64` 字段须保留完整 64 位精度。实现时从上述 Protobuf 定义生成消息类型。示例中的文本表示仅供阅读。

## 场景输入、动作与复制

| 发送 → 接收 | 参数与处理 |
| --- | --- |
| PLAYER_INPUT → INPUT_RECEIPT | `PlayerInput{input_seq,state}`。序号在当前绑定内从正数递增，state 是完整控制状态，最多 768 字节。已装配的地图移动模块支持单字节 x/X、z/Z 表示相应轴正/负方向，ASCII 字符 `0`（0x30）停止。寻路使用字节 n 后跟 X、Z 两个无符号单字节地图坐标（米）。回执按 input_seq 关联。 |
| PLAYER_ACTION → ACTION_RECEIPT | `PlayerAction{request_id,action_id,target_entity_id,target_generation,aim_x,aim_z,expires_at_unix_ms}`。根据游戏动作填目标和方向，可选截止为 Unix 毫秒。可靠发送，动作号在角色生命周期内递增。重试使用原号和原参数。APPLIED 回送原提交 Tick。命中、生命和位姿以权威状态为准。 |
| REPLICA_POLL → REPLICA_BLOCK | 可按次拉取或可靠开启订阅。关注目标填写 focus_entity_id 和 focus_generation。以实体、生命周期、可见代次和快照号安装状态。BLOCK_BASELINE 为绝对位置，BLOCK_DELTA 是相对指定 baseline_id 的偏移。遇未知基线，保留已安装状态并以 rebuild=true 请求重建。BLOCK_REMOVE 结束对应可见代次。 |
| 服务端 → REPLICA_WARNING | 可靠通知给出来源、来源代次、动作请求号、预计生效 impact_tick 和采样步。按同一来源生命周期与动作号去重。overflow 表示本批只列出部分威胁。 |

坐标以米为单位，Y 向上。本人状态的 `last_input_seq` 是预测校正水位，`pose_tick` 是位姿采样步。网关在预算内按近景、普通、远景最高 20/10/2 Hz 发送。APPLIED 表示服务器已执行。EXPIRED、STALE、SUPERSEDED 对应该输入已过期、绑定或序号过时、被更新输入覆盖。BUSY 表示暂忙，UNKNOWN 表示结果待定，STALE_ROUTE 表示承载已变，可重连当前场景。REJECTED 表示请求无效、未获授权或执行前取消。[复制契约](Phase8.md)

## 角色资产

这些消息使用可靠流，并要求已入场绑定。发送前持久保存同一角色的非零请求号。查询只填请求号，商品和数量置零。一次新的主动购买或使用要分配新号。[资产协议](../proto/realtime.proto) · [购买与道具验收](Phase9.md)

| 发送 → 接收 | 完成点 |
| --- | --- |
| PURCHASE、PURCHASE_QUERY → ASSET_RESULT | `AssetCommand{request_id,product_id,quantity}` 购买游戏登记的商品。ASSET_COMMITTED 返回原 operation_id、成交时的余额和物品数量。 |
| ITEM_USE → ASSET_RESULT | product_id 填游戏的物品标识，quantity 填使用数量，目标场须启用持久效果。ASSET_COMMITTED 表示扣除已提交。 |
| ITEM_USE_QUERY → ITEM_USE_PROGRESS | 同一 AssetReceipt 的 progress 分别为 ITEM_DEDUCTED（已扣除）、ITEM_APPLY_COMMITTED（世界已确认生效）、ITEM_REFUNDED（已补偿）。实际生命值随 Scene 复制发布。 |

例如，首次发送 `PURCHASE` 时保存 `AssetCommand{request_id:701, product_id:7, quantity:2}`。回包丢失后，通过当前已入场连接发送 `PURCHASE_QUERY`，载荷只填 `request_id:701`。购买与消耗共用角色内的资产请求号空间。

ASSET_UNKNOWN 时用原号查询，ASSET_NOT_FOUND 时可用原号和原参数重发。ASSET_CONFLICT 表示同号异参，ASSET_STALE 需要恢复当前角色会话，ASSET_BUSY 可稍后重试。持久击杀由服务器结算。death_pending 期间击杀仍待确认。

## 选角后的公共业务

用 `PUBLIC_COMMAND` 承载 `pop.business.Request`，填写外层非零 request_id 和一个域载荷，接收 `PUBLIC_RESULT / pop.business.Reply`。聊天改用 CHAT_COMMAND/CHAT_RESULT。外层 request_id 关联这次收发。修改业务还需填写内层稳定请求号。外层 DONE 后继续检查对应域结果，UNKNOWN 按原业务号查询，BUSY 可稍后再发。[公共信封](../proto/business.proto)

| 能力 | 主要调用与结果 |
| --- | --- |
| 社交与组队 | community 的 ADD_FRIEND、REMOVE_FRIEND、BLOCK、UNBLOCK、QUERY_RELATION 使用 target_id。CREATE_GROUP 选择 PARTY 或 GUILD。按 group_id 邀请、加入、退出或查询。QUERY_GROUP 传零组号可取本人邀请。返回 status、reason 和组或关系状态。[字段](../proto/community.proto) |
| 在线频道 | JOIN_CHANNEL、SEND_MESSAGE、LEAVE_CHANNEL 使用 group_id，发送附 text。主动推送外层 request_id 为零，按组内 message_id 去重。退队或撤权后停止收发。收到 subscription_closed 或重连后需重新申请加入。仅接收加入后的消息。[频道协议](../proto/community.proto) |
| 首次匹配 | ENQUEUE 使用 queue_id。用 ticket_id 执行 ACCEPT_MATCH、QUERY_MATCH、CANCEL_MATCH。整组席位就绪后读取 match_id 和 space_id，再调用 ENTER_WORLD。取消成功释放未用席位。[联机用例](../tests/community_client.py) |
| 排行与邮件 | season 的 QUERY_RANK 和 QUERY_SETTLEMENT 使用 period_id。CLOSING 表示等待截止前积分，SEALED 后可读取最终排名与奖励。LIST_MAIL 按 next_offset 翻页，QUERY_GRANT、CLAIM_MAIL 使用 grant_id，领取另带稳定 request_id。claimed 返回原资产 operation_id，pending 可继续查询。[字段](../proto/season.proto) |
| 市场 | market 的 CREATE 填 item_id、quantity、currency_id、整单 price，独立物品附 instance_id。LIST 按 after 翻页。BUY、CANCEL、QUERY 使用 order_id，也可凭创建请求号查询。LISTED 后可购买。COMMIT_DECIDED 仍在结算，双方完成后才是 COMPLETED，撤销完成为 ABORTED。[字段](../proto/market.proto) |

选角后允许调用的服务取决于部署配置和游戏授权。积分上报、封榜、发奖、交接与规则发布由可信服务调用。客户端只处理自己通过 Gateway 获得的角色、实体与业务结果。
