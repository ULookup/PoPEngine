# 第五阶段 · 集群控制、检查点与部署

本文说明 Space 如何在真实 GameWorker 之间转移写权，以及检查点恢复和发布的完成条件。隔离验收使用无界面协议驱动，显式加载带样例实体和地图的配置。[验收部署配置](../tests/fixtures/cluster/compose.yaml)

## 归属与交接

每个集群 Worker 启动时取得新的进程 UUID，预热配置中的地图、实体模板、Lua 宿主与可安装规则。配置顶层 `cluster` 后，各 Space 以只读状态启动。节点代理从自己启动的子进程取得 UUID 和就绪事件，向 etcd 注册有租约的端点与制品标识。重启产生新 UUID，使复用相同监听端口的旧请求失效。省略 `cluster` 的原有静态配置仍按原方式启动。[Worker 入口](../apps/process.cc) · [节点代理](../tools/worker_node.py)

Control 的常驻管理进程用本次 Control 实例的 UUID 申请 etcd 候选资格，在 MySQL 世界分片上获得有期限的任期。新建 Space 和转移所有权时，事务先锁定 `control_guard`，再锁定 `space_guard` 和交接记录。期望放置带有单调版本，通过比较修订号发布至 etcd。数据库保留原 `transfer_id`、两端实例、代次、冻结或退出证据及恢复包摘要。[世界分片安装清单](../storage/cluster.sql) · [所有权过程](../storage/procedures/pop_cluster_command.sql) · [集群存储接口](../tools/cluster/control.py)

| 完成点 | 可观察行为及重试依据 |
| --- | --- |
| PREPARING、COPYING | 协调器核对目标进程、制品和预热的 Space，在数据库登记搬迁，将持久检查点装入只读目标。该阶段源继续执行。 |
| FROZEN | 正常搬迁时，源 Scene 在 Tick 边界关闭执行并返回最终包。故障接管时，节点代理对原 UUID 的直接子进程取得退出状态，协调器使用最近成功保存的恢复包。心跳消失或 RPC 超时会使操作等待证据。 |
| CANCELLED | 在归属提交前，可以用原交接 ID 取消。主库记录取消并恢复原期望放置，源 Worker 独立核对取消号、实例与原代次后在安全点恢复运行。迟到的冻结请求会被拒绝。 |
| COMMITTED | 完整恢复包已经上传 S3 并回读校验。一个 MySQL 事务根据冻结记录核对源写权、最终 Tick 与摘要，推进承载代次。旧实例之后的检查点写入被拒绝。 |
| ACTIVATED | 目标经自己的数据库连接复核已提交实例及代次，在新代次恢复位姿、输入水位、规则状态和 Grid，重放检查点以后的规则发布决定，然后开放运行。运维端可通过原交接 ID 查询。样例 Gateway 在新归属生效后刷新到该实例，驱动重连取得全量基线。 |

节点代理来不及记录退出且源也无法确认冻结时，目标保持只读。本阶段实现进程退出与完整场景冻结两种证据。整机掉电且没有节点回执时，需要可信基础设施隔离适配器才能继续自动接管。样例交接保留在 `ACTIVATED` 供查询，预热的源资源可在排空退出时回收。阶段十一提供显式 `clean` 命令，在可信节点证明源已退出、后继已保存新检查点后记录 `CLEANED`。[阶段十一操作说明](Phase11.md) · [管理编排](../tools/space_manager.py) · [样例网关路由](../tests/fixtures/cluster/sample_gateway.py)

`POP_WORLD` 决定 etcd 中 Worker 注册、期望放置和进程退出证据的目录前缀。既有部署的默认世界名为 `sample`，升级时沿用原值才能继续发现同一世界的记录。

## 场景与规则的恢复边界

协调器按五秒周期调度检查点，上传和数据库登记在 Scene 线程外执行。样例快照包含 Space、承载代次、Tick、实体及会话代次、坐标、最后采纳的输入序号、持续输入的到期时间、统计水位、地图与规则配置标识、Lua 样例整数状态。恢复拒绝错场、错误 Schema 或不匹配的资源版本，重建本地索引。重复冻结返回同一份不可变状态。保存水位落后超过 200 Tick 时，分片暂停新成员准入，收到持久保存确认后可恢复准入。[私有快照格式](../engine/scene/space_checkpoint.proto) · [安全点实现](../engine/scene/space_management.cc)

兼容的样例规则先在目标 Space 的宿主中验证，再将稳定的 `release_id` 和包版本写入世界分片，最后在该 Space 的安全点替换引用。数据库提交时分配发布序号，场景与检查点都保留已安装水位，迟到的旧发布无法覆盖新决定。同一分片的其他 Space 继续使用原包。恢复时先按包内版本还原检查点，再应用数据库里更新的发布决定。故障后的普通位姿回到最近已落地的 Tick，已超时的持续输入结束。真实角色换图、奖励、死亡、道具效果及其序列合并随对应业务阶段接入。[阶段顺序](../DevelopPlan.md)

升级支持动态入场的 Worker 时，应先升级目标 Space 的所有候选接管实例，再开放动态入场。快照沿用 Schema 1；新版本可以读取含预置实体的旧快照。旧版本恢复地图时会按本机预置的实体清单校验，遇到动态创建的 Avatar 会拒绝该快照并保持目标只读。

## 构建与操作

使用仓库原有工具链。启用 `POP_BUILD_CLUSTER` 时需要 etcd-cpp-apiv3 的 CMake 包 `etcd-cpp-api`、AWS SDK for C++ 的 S3 与 Core、MySQL 8 客户端开发包，以及配套的 gRPC C++ 代码生成插件。构建生成四个服务进程、管理客户端 `cluster_worker` 及存储适配器 `cluster_store`。在服务容器或本机 PATH 中放入后两个可执行文件，也可设置 `POP_CLUSTER_WORKER`、`POP_CLUSTER_STORE` 指向它们。

```bash
export VCPKG_ROOT="$HOME/tools/vcpkg"
cmake --preset linux-gcc -DPOP_BUILD_CLUSTER=ON
cmake --build --preset linux-gcc
ctest --preset linux-gcc -R '^(ClusterHandoff|SpaceCheckpointBoundary|SpaceRuleBinding)$' -V
python3 -B tests/recovery_drill.py
```

运维命令通过运行 Control 的服务用户私有目录内的 Unix 套接字提交。协调器到 Worker 的控制 RPC 独立使用双向 TLS，调用者的证书 SAN 必须匹配 Worker 清单中的协调器角色。下例中变量分别取自本次部署的注册和制品清单。

```bash
python3 tools/space_manager.py --socket "$CONTROL_SOCKET" place 101 "$SOURCE_INSTANCE"
python3 tools/space_manager.py --socket "$CONTROL_SOCKET" checkpoint 101
python3 tools/space_manager.py --socket "$CONTROL_SOCKET" release 101 "$PACKAGE" "$RELEASE_ID"
python3 tools/space_manager.py --socket "$CONTROL_SOCKET" drain "$SOURCE_INSTANCE"
python3 tools/space_manager.py --socket "$CONTROL_SOCKET" move 101 "$TARGET_INSTANCE" "$TRANSFER_ID"
python3 tools/space_manager.py --socket "$CONTROL_SOCKET" transfer "$TRANSFER_ID"
```

`cancel "$TRANSFER_ID"` 可撤销已发起且尚未提交的新归属。同一操作号可查询或重试，取消号保存在世界分片。若协调器在取消与源恢复之间退出，接替的协调器会按此记录继续。

`drain` 返回该实例仍在执行的 Space 列表。运维端先迁完列表中的各场，核对列表为空后再终止旧进程。已决定的交接可用相同 ID 重试，协调器重启后也会从持久状态继续推进。样例网关按激活后的路由重建连接，已有的公网 Protobuf 字段和编号沿用阶段二至四的定义。带玩家的无感路由切换与会话重连属于后续登录和业务迁移验收。

## 部署与制品

镜像打包工具从 Linux 发布构建收集四个进程、集群适配器和 Python 运行环境。Worker 按部署配置加载地图和规则，默认放置列表为空。演练需要的资源由测试用的 Compose 配置挂载。Helm Chart 提供 Gateway、GameWorker、Platform 与 Control 的工作负载和 Service。配置按发布修订号生成，Worker 使用 StatefulSet 的 OnDelete 策略。滚动脚本先扩出新版 Worker，等实际注册就绪，再逐场排空旧实例并更换 Pod。长期数据库和对象存储由部署环境提供。[本机部署、观测查询与集群发布手册](../deploy/README.md) · [滚动更新脚本](../deploy/roll_workers.py)

## 复现与观测

`ClusterHandoff` 使用独占的 Compose 项目、随机回环端口、临时证书与数据库凭据。测试从正式节点代理启动 Worker，经 Gateway 投递样例移动，再以同一交接 ID 重试，验证旧实例持久写入拒绝以及目标保留原输入序号。驱动挂起进程以制造 RPC 超时，检查归属仍在原实例，随后终止进程，等待节点代理确认退出，恢复到第三个承载代次。每次运行输出实际切换与恢复 Tick。[隔离协议驱动](../tests/cluster_handoff.py) · [Compose 依赖](../deploy/compose.yaml)

`SpaceCheckpointBoundary` 使用显式 Tick 和迟到的真实计算结果检验冻结边界，分别检查生成快照、确认快照落地时的准入结果。`SpaceRuleBinding` 覆盖同分片规则隔离、损坏恢复包拒绝，以及预装和激活后的可观察状态。[冻结与水位用例](../tests/space_checkpoint_test.cc) · [规则隔离与恢复用例](../tests/space_rule_binding_test.cc)

Control 和 Worker 代理可通过 `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT` 输出 OTLP/HTTP JSON。一次交接的跨度包含控制请求、Worker 安全点与存储提交，可凭 `transfer_id` 查找。设置 `POP_METRICS_LISTEN=127.0.0.1:9100` 可抓取该进程的 `/metrics`，不同代理需选各自的监听地址。队列长度、积压字节、最老等待时间按通道聚合，检查点落后量按 Tick 记录。[观测实现](../tools/cluster_observe.py)

备份演练从独立源库生成一致备份，兼容扩展字段后用旧列集合继续写入。恢复库只重放到指定 binlog 坐标，查询核对边界内外的实际样例提交。该演练覆盖开发环境单主库，生产 InnoDB Cluster 多数派和跨节点容灾另行验收。[隔离恢复演练](../tests/recovery_drill.py)

## 本次运行记录

2026-11-29 在 Linux 的 `linux-gcc` 构建目录编译了四个服务进程、Worker 管理客户端和集群存储适配器。`ClusterHandoff` 最终运行用时 54.79 秒。

| 操作 | 观察结果 |
| --- | --- |
| 取消冻结中的 Space 102 | 源在 Tick 15 冻结，取消后在原代次继续推进，随后到达的旧冻结请求被拒绝。 |
| 计划迁移 Space 101 | 首次取样为 Tick 90，交接 `planned` 在 Tick 155 冻结并完成。驱动重连后取得全量基线，实体位置与输入序号连续。 |
| 挂起并终止第二个 Worker | 挂起时归属仍在原实例，节点代理确认进程退出后，`takeover` 从 Tick 320 恢复。目标重放了检查点之后提交的规则决定，承载代次依次为 1、2、3。 |
| 从网关查交接 | 网关新路由日志与协调器、数据库提交和 Worker 冻结跨度均可按同一 trace ID `097ee90e6917abb7acd483c883ae98a8` 定位。 |

三个 Worker 在此次协议演练中共用本次构建的二进制，节点分别登记 `v1`、`v2`、`v3` 制品标识。

打包后的四类服务在独立 Compose 项目中启动，两名 Worker 分别登记了本次启动的 UUID，Platform 的 `/healthz` 返回 `serving`。部署演练使用的旧测试库存储过程缺少冻结检查，Worker 在 `COPYING` 拒绝执行。将该库更新至最终过程后，原操作号 `demo-101` 在 Tick 1689 完成冻结，代次从 1 迁至 2。原 Worker 排空后以 `popengine-phase5-r2` 标识重建、预热并重新注册，经 `roll-101` 在 Tick 13105 接回该场，持久状态为 `ACTIVATED`，代次为 3。

Loki 按 `demo-101` 查到 112 条记录，包含目标激活事件。Tempo 按 trace ID `8b4cf129f92c555abbf805b2aaa68f1c` 查到 13 种跨度，包含源冻结、目标恢复与激活，以及所有权事务提交。Prometheus 三个目标均为 `up=1`，可查询队列与检查点指标。Grafana 健康端点报告数据库正常。

Helm 3.17.3 已渲染 12 个 Kubernetes 对象，覆盖四份角色配置、四个工作负载和四个 Service。此次环境没有运行 Kubernetes 集群，Pod 级滚动发布和多故障域接管仍待实机验证。

隔离备份恢复演练使用两套 MySQL。源库和恢复库以 `pop-bin.000003` 的位置 1094 和 2171 界定重放区间，核对恢复了业务记录 101、102，边界后的记录 103 仍在源库。回归验证通过了控制 RPC、实时输入和场景复制三个网络用例，以及覆盖邮箱、输入、场景提交、工作结果、规则绑定和检查点边界的六个运行时用例。
