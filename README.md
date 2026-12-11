# PopEngine

本指南说明如何在 Linux 上构建和运行 Gateway、GameWorker、Platform 和 Control。默认配置用于空载启动。回环传输用例使用预置会话，正式登录用例从账号认证开始，经 Gateway 进入权威 Space。[进程与 Space 职责](docs/Phase1.md) · [传输与回环驱动](docs/Phase2.md)

四个进程的通信路径见[当前运行架构图](docs/Architecture.md#31-当前运行架构)。

阶段 3 的 `DataRecovery` 使用独立计数器样例验证 MySQL 异步事务、RabbitMQ 可靠投递和 Redis Cluster 读视图。同时启用 `BUILD_TESTING` 与 `POP_BUILD_DATA` 时构建该用例。所需 SDK、构建命令和恢复场景见[阶段三实现与验收](docs/Phase3.md)。

阶段 4 在 GameWorker 装配小地图、Jolt 碰撞、Detour 导航和 Lua 规则，经 Gateway 提供按观察者的实体复制。测试目标 `scene_fixtures` 在构建目录的 `tests/fixtures/scene/` 下生成院落地图、规则包和配套 Worker 配置。[样例运行与复制验收](docs/Phase4.md)

阶段 5 通过 `POP_BUILD_CLUSTER` 启用多 Worker 运行。在隔离环境中可以迁移正在推进的 Space、挂起或终止源进程、按原交接 ID 查询归属，并从 S3 检查点恢复。构建依赖、管理命令、部署和演练入口见[阶段五集群控制与恢复](docs/Phase5.md)。

阶段 6 通过 `POP_BUILD_SESSIONS=ON` 启用账号登录、角色选取、入场和重连。两个无界面客户端分别通过 QUIC 与 TCP/TLS 入场，安装基线后可移动。切换 Gateway 重连时保留原角色与席位，Scene 拒绝旧连接的输入。[正式接入配置与双端验收](docs/Phase6.md)

阶段 7 的地图可通过游戏规则包装配角色阻挡、击退、瞬发、范围和投射物查询。客户端通过可靠流提交离散动作，再按权威位姿与输入水位纠偏。两套测试配置在同一地图上交换攻击与闪避的优先级。[战斗配置、完成点与验收](docs/Phase7.md)

阶段 8 在单场权威下并行计算战斗和复制候选，正式会话可订阅分档状态与可靠来袭预警。[调度与协议](docs/Phase8.md)

阶段 9 接通购买、角色资产查询、持久死亡奖励和消耗品的生效或补偿。游戏项目提供商品与规则数据。[安装与结算完成点](docs/Phase9.md)

阶段 10 提供首次匹配入场、在线频道、社交关系、赛季排行、邮件附件与跨分片市场。无界面协议驱动可经正式 Gateway 选角并执行公共业务。[部署、调用与验收入口](docs/Phase10.md)

阶段 11 提供游戏服务授权换图、Player 写权交接和带已入场成员的整场恢复。客户端接入文档汇总公网消息、调用顺序、重连和幂等查询。[客户端接口文档](docs/ClientAPI.md) · [阶段十一开发计划与服务端验收](docs/Phase11.md)

## 数据表

世界分片的集群控制使用四张守卫、交接和发布表。[control_guard](storage/tables/control_guard.sql) · [space_guard](storage/tables/space_guard.sql) · [space_transfer](storage/tables/space_transfer.sql) · [space_release](storage/tables/space_release.sql)

启用正式会话时，分别在账号分片安装认证与票据消费表，在角色分片安装会话与请求记录，在世界分片安装 Space 准入配置、授权与席位表。[账号安装入口](storage/auth.sql) · [角色安装入口](storage/player.sql) · [世界准入安装入口](storage/admission.sql)

`DataRecovery` 使用的五张 `sample_*` 表和 ODB 映射随测试夹具单独安装。[阶段三测试表](tests/fixtures/phase3/storage/tables)

## 构建

在仓库根目录执行。需要 GCC、CMake 3.22 以上、Ninja、vcpkg 和 MsQuic 共享库。Ubuntu 22.04 可用仓库脚本在构建目录安装指定版本的 MsQuic；已有 SDK 的环境可设置 `MsQuic_ROOT`。网络验收另需 Python 3、OpenSSL 命令行和 Nginx，可通过 `POP_NGINX_EXECUTABLE` 指定 Nginx 可执行文件。

```bash
export VCPKG_ROOT="$HOME/tools/vcpkg"
./scripts/install-msquic-sdk.sh
cmake --preset linux-gcc
cmake --build --preset linux-gcc
ctest --preset linux-gcc
```

发布构建在独立构建目录设置 `-DBUILD_TESTING=OFF`，只消费部署配置指定的资源。

四个可执行文件位于 `build/linux-gcc/`。默认由 vcpkg 清单解析 Boost、OpenSSL、Protobuf、gRPC 和用于 Auth 口令校验的 `argon2`。

若使用系统开发包，配置时可执行 `cmake --preset linux-gcc -DVCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON`。该模式需要 Boost.Asio/Beast、OpenSSL、Protobuf、gRPC C++、配套的 `protoc` 和 `grpc_cpp_plugin`。编译 Auth 凭据组件还需要 `argon2.h` 与可链接的 libargon2，Ubuntu 对应开发包为 `libargon2-dev`。已有的 yaml-cpp、spdlog、Lua 仍由 vcpkg 管理。

## 本地运行

在不同终端中分别执行所需的进程。它们可按任意顺序独立启动，看到 `event=ready` 即完成本地装配。按 Ctrl+C 或向 PID 发送 SIGTERM，等候 `event=stopped` 和退出码 0。

```bash
build/linux-gcc/gateway --config configs/gateway.yaml
build/linux-gcc/game_worker --config configs/game_worker.yaml
build/linux-gcc/platform --config configs/platform.yaml
build/linux-gcc/control --config configs/control.yaml
```

GameWorker 默认使用空的放置列表 `spaces: []`。要运行两个空场，可显式指定 [Worker 验收配置](tests/fixtures/runtime/two_spaces.yaml)。每个已放置的 Space 只需指定 `space_id` 和 `scene_shard`。空场每 50 ms 推进一步，首步及每 20 步输出一次 `event=tick`。其中 `entities` 是绑定数，`inputs`、`dispatched` 和 `commits` 分别累计已处理的输入、已派发的任务和已提交的结果。空场这四项均为 0。`tick_lag_ms` 表示相对本步截止点的迟到量。[GameWorker 配置](configs/game_worker.yaml)

进程内生产者通过 `GameWorker::bindEntity` 在目标 Space 安装实体及会话绑定，收到完成回执后，通过 `postInput(space_id, input, trace)` 投递完整控制状态。旧配置中的实体字段会被忽略。原 `game_worker --input` 移动演示已迁至显式验收场景，以下命令走实际 GameWorker、计算线程和 Scene 提交路径。

```bash
ctest --preset linux-gcc -R '^WorkerIngress$' -V
```

每个 Space 的四类队列分别限制条数、字节和年龄，`per_source` 限制一次取件中同一来源的数量。日志中的 `lane` 值 0、1、2、3 依次对应控制请求、连续输入、工作结果、后台任务。队列字节预算计入消息对象大小、跟踪串容量以及输入、快照或结果缓冲区的容量。结构化日志使用有界异步缓冲，写端过载时可覆盖最旧的日志条目。

## C++ 日志

在进程、分片和服务代码中包含项目日志头文件。两个宏都支持编译期格式检查，可直接传入格式串和参数。

```cpp
#include "engine/core/log.h"

LOG_INFO("event=space_started space={} tick={}", space_id, tick);
LOG_ERROR("event=space_failed space={} reason={}", space_id, reason);
```

进程入口在配置校验后初始化日志。普通事件写入 stdout，错误写入 stderr，均携带进程角色和实例标识。配置解析等早期错误直接写入 stderr。

## 复现验收

| CTest 用例 | 可以核对的行为 |
| --- | --- |
| `TwoSpaces` | 错峰启动两个 Space，在 A 绑定两个实体，用相同序号向相反方向移动。检查 B 空载推进、追帧上限、输入失效和会话重绑。 |
| `WorkResults` | 检查正确结果只提交一次，版本或阶段错误、迟到以及绑定失效后的结果被丢弃。 |
| `MailboxLimits` | 验证输入合并、字节预算、出队年龄、来源配额，以及控制请求的完成、过期和停机取消回执。 |
| `WorkerIngress` | 经进程内入口安装绑定并投递输入，等待真实计算线程的结果在 Scene 提交，同时检查未知 Space 和停机后的投递结果。 |
| `ProcessLifecycle` | 启动四个实际进程，检查空场持续推进且后台工作量为零，发送 SIGINT 或 SIGTERM 并等待各进程退出。 |
| `UnassignedWorker` | 以空放置列表启动 Worker，验证分片就绪、无场景创建和有序停机。 |
| `InvalidConfig` | 用错误角色、缺失队列预算和重复 Space 绑定启动，检查退出状态与报错字段。 |
| `TransportQueue`、`InputBatching` | 核对帧长度、在途发送计费、可替换项合并，以及批量输入的分组和拒绝回执。 |
| `RealtimeIngress` | 以真实 QUIC、TCP/TLS 和内部 mTLS 连接核对输入序号、提交 Tick、已发布状态、证书及慢连接隔离。 |
| `CombatScene` | 显式推进同 Tick 的阻挡、击退、闪避、范围效果和跨格弹体，检查当前遮挡、请求重试与接管后的在途效果。 |
| `SessionAdmission` | 分别通过 QUIC 和 TCP/TLS 登录两个账号，验证单次取票、角色归属与 Space 授权、双方基线与移动、重复入场及跨 Gateway 重连。 |
| `ReplicaScheduling` | 按显式 Tick 检查复制分档、跨页视图、发送预算和可靠升档。 |
| `SessionAssets`、`AssetFencing` | 经正式网关或隔离的数据库与消息入口检查丢回包、重试、跨分片入账与旧写权。 |
| `PlatformHttpsHealth`、`ControlRpcDeadline` | 通过 Nginx HTTPS 读取 Beast 健康端点，并通过双向认证的 gRPC 验证就绪查询、截止和取消。 |

单独复现旧结果时可执行 `ctest --preset linux-gcc -R '^WorkResults$' -V`。整轮执行输出保存在 `build/linux-gcc/Testing/Temporary/LastTest.log`。
