# 阶段五部署与恢复

本文说明怎样把已编译的四类进程装入镜像、在独立私网上移交样例 Space，以及在 Kubernetes 中发布新版 Worker。命令从仓库根目录执行。[阶段五运行契约](../docs/Phase5.md)

## 服务镜像与本机启动

Linux x86-64 构建主机需要系统 Python 3、strip、ldd、Docker Compose 和阶段五 SDK。正式构建可在关闭测试的目录中只编译六个服务及管理入口。镜像打包这些 ELF、运行库、Python 标准库和 Worker、Control 管理模块，进程以 UID 65532 运行。构建参数和 SDK 见[阶段五运行契约](../docs/Phase5.md)。

```bash
cmake --preset linux-gcc -B build/release -DBUILD_TESTING=OFF -DPOP_BUILD_CLUSTER=ON
cmake --build build/release --target gateway game_worker control platform cluster_worker cluster_store
python3 -B deploy/package.py --build build/release --image popengine:phase5-local
pop_local="$(mktemp -d)/world"
python3 -B deploy/prepare_local.py "$pop_local"
pop_compose=(docker compose --env-file "$pop_local/.env" -f deploy/compose.yaml -f deploy/compose.apps.yaml)
"${pop_compose[@]}" up -d --wait
"${pop_compose[@]}" ps
```

准备脚本写入随机 Compose 项目名、随机凭据和有效期为一天的本地证书。MySQL、etcd 和 MinIO 的宿主端口由 Docker 分配并绑定回环。MySQL 在新卷初始化时执行世界分片 DDL，启动任务通过 AWS SDK 创建检查点桶。两名 Worker 以空放置列表完成注册。Gateway 同时监听 TCP/TLS 与 QUIC。业务地图、脚本及配置包由部署方随发布版本挂载，Worker 配置填写对应文件路径。已有数据库的列变更通过受控迁移发布。

## 双 Worker 交接演练

在已经启用 `BUILD_TESTING` 的独立构建目录生成场景验收资源。以下命令在这个本地项目的 Worker 尚为空载时加载专用配置和只读资源，预热 Space 101、102 及实体绑定。使用其他测试构建目录时，可将 `POP_SCENE_FIXTURES` 指向其 `tests/fixtures/scene/` 绝对路径。[样例配置](../tests/fixtures/cluster/game_worker.yaml) · [Compose 演练挂载](../tests/fixtures/cluster/compose.yaml)

```bash
cmake --build --preset linux-gcc --target scene_fixtures
pop_compose+=(-f tests/fixtures/cluster/compose.yaml)
"${pop_compose[@]}" up -d --wait
get_worker() {
  "${pop_compose[@]}" exec -T "$1" /usr/bin/python3 -c "print(open('/tmp/worker.ready').read())"
}
pop_manage() {
  "${pop_compose[@]}" exec -T control /usr/bin/python3 /opt/pop/tools/space_manager.py \
    --socket /tmp/pop/control.sock "$@"
}
worker_a="$(get_worker worker-a)"
worker_b="$(get_worker worker-b)"
pop_manage place 101 "$worker_a"
pop_manage checkpoint 101
pop_manage drain "$worker_a"
pop_manage move 101 "$worker_b" demo-101
pop_manage transfer demo-101
pop_manage owner 101
```

保留 `$pop_local/.env` 可再次访问该项目。原项目存在有效归属时，滚动更新应先预热新实例、排空旧实例并确认交接。实验结束后 `"${pop_compose[@]}" down --volumes` 释放此项目的测试数据。

## 日志检索、指标与追踪

启动观测或交接演练前，给上面的数组追加 `-f deploy/compose.observe.yaml`。Docker 将各角色的标准输出限量异步投至 Collector 的 Fluent Forward 接收器，Collector 将日志送至 Loki，并将控制器与 Worker 的 OTLP 跨进程追踪送至 Tempo。Prometheus 每五秒采集两个 Worker 和 Control。Grafana 预置这三个数据源，执行 `"${pop_compose[@]}" port grafana 3000` 取得回环入口，用 admin 和环境文件中的随机 `POP_GRAFANA_PASSWORD` 登录。多个采集栈并行运行时为每个项目指定不同的回环 `POP_LOG_PORT`。

| Grafana Explore 数据源 | 查询 |
| --- | --- |
| Loki | `{service_name="popengine"} |= "demo-101"`，取 `transfer_stage` 的 `trace_id` 或报错位置 |
| Tempo | 用该 `trace_id` 查 `space.transfer`、数据库提交、Worker 端冻结与激活的跨度 |
| Prometheus | `popengine_queue_oldest_milliseconds`、`popengine_checkpoint_lag_ticks`、`popengine_checkpoints_total`，按 instance、lane 或 result 区分积压与恢复 |

Loki 的结构化元数据通过 OTLP HTTP 接入。Collector 的导出和服务端业务决策分属不同队列。[Grafana 的 Loki OTLP 接口](https://grafana.com/docs/loki/latest/send-data/otel/)

## Kubernetes 与滚动发布

Helm Chart 有四个角色副本池、角色 Service、版本化配置和独立的 Worker StatefulSet。应用连接已有 MySQL Router 主写端点、etcd 与 S3 桶。先在专属 namespace 配置以下资源，再安装 Chart。

| 资源 | 内容 |
| --- | --- |
| `pop-world` Secret | 协调器的 `POP_DB_HOST/PORT/NAME/USER/PASSWORD`、`POP_ETCD_ENDPOINT`、`POP_S3_ENDPOINT/BUCKET`、`AWS_ACCESS_KEY_ID`、`AWS_SECRET_ACCESS_KEY` 和 `AWS_REGION`。在单主 Group Replication 集群设置 `POP_DB_GROUP_REPLICATION=1`。 |
| `pop-worker-world` Secret | Worker 登记及退出证明使用的 etcd 配置，激活核验使用的主写端点及只读检查权限。按服务身份限制 etcd 路径和数据库授权。 |
| 后端 TLS Secret | 可通过 `backendTlsSecrets.control` 和 `backendTlsSecrets.game_worker` 将对应身份挂载到 `/etc/pop/backend`。环境 Secret 中指定 `POP_DB_CA`、`POP_ETCD_CA/CERT/KEY`、`POP_S3_CA` 各自文件路径。 |
| 三个服务证书 Secret | 每份含 `ca.crt`、`tls.crt`、`tls.key`。默认 Secret 名及替换键见 values.yaml。Worker 的证书 SAN 为 worker，控制器为 coordinator，Gateway 为 gateway 并配所需公网 SAN。每个角色仅挂载自己的私钥。 |
| Worker 资源 | 空场是默认配置。通过 `--set-string workerResourcesClaim=资源卷名` 为 Worker 只读挂载已有 PVC 到 `/opt/pop/resources`。用 `--set-file config.game_worker=发布配置.yaml` 指定 Space、规则版本与对应的文件路径，资源卷需支持各目标节点读取。 |
| 配置与网络 | 通过 `config` 覆盖各角色配置。公网 UDP/TCP 接入转到 Gateway 7443。平台 HTTP 8080 交给受控 HTTPS 前端。配置 Prometheus 抓取带注解的 Pod，并以 `otlpEndpoint` 指向已有 Collector。 |

启用正式会话并滚动迁移 Player 时，在 `workerPlayerPort`、`workerAttachPort` 指定实际监听端口。向 Control 注入对应角色主写库配置，给 Gateway 提供读取当前 World 的 `workers/`、`player-shards/` 租约的权限。滚动操作先封闭源 Player 的新角色持有，再迁出有归属的角色和 Space。[角色与场景交接](../docs/Phase11.md#运行与交接查询)

首次发布应给所有节点配置可拉取的镜像、确定的镜像引用和制品标识，并提前创建检查点桶。世界主写库的手工初始化命令从仓库根目录运行，连接参数指向待安装的库。

```bash
mysql --batch --skip-comments "$POP_DB_NAME" < storage/cluster.sql
```

分发时保留 `storage/tables/`、`storage/views/` 与 `storage/procedures/` 相对安装清单的位置。MySQL 客户端按清单顺序读取子文件，遇错退出。已有数据库的列变更仍通过版本迁移发布。[世界分片安装清单](../storage/cluster.sql) · [按表列出的定义](../README.md#数据表)

```bash
helm upgrade --install pop deploy/helm/popengine -n pop-world \
  --set-string image="$POP_IMAGE_REF" --set-string artifact="$POP_ARTIFACT" \
  --set-string otlpEndpoint="$POP_COLLECTOR"
```

Worker 使用 OnDelete。升级 Chart 后，从拥有本 namespace 操作权限的运维机执行以下命令。脚本以期望的新版本增开一个临时副本，等待实际注册，逐个对旧实例调用 DRAIN，按原交接号验证已激活，每次确认空载后才交由 StatefulSet 重建。最后移回临时承载的 Space 并缩回约定副本数。故障中断会留下可查询的转移记录和存活副本。修复失败原因后用相同 release、namespace 和最终副本数重试。

```bash
python3 -B deploy/roll_workers.py --namespace pop-world --release pop --replicas 2
```

## 数据库恢复演练

`python3 -B tests/recovery_drill.py` 创建两个独立项目和数据库。它对首笔样例守卫做一致备份并保留 binlog 坐标，在线扩展可空字段，以原列单写入下一笔，再从备份恢复到新库并用 MySQL 的复制 SQL 线程追到指定事务末尾。它核对恢复库中原行、新列及边界后的第三笔提交，最后清理两套测试卷。实际恢复数据只写入本轮专用库。

需要阶段三伴随依赖时，在首次启动前将 `-f deploy/compose.data.yaml` 追加到 Compose 数组，可启动单成员 RabbitMQ 与三主 Redis Cluster。完整事务、MQ 投递及缓存重建仍由 DataRecovery 用例通过 MySQL Router 验收。

本机 Compose 演练使用单 MySQL、单 etcd、单 MinIO。多故障域多数派、对象存储灾备及长期容量属于独立部署验证。

## 本次隔离验收记录

2026-11-29，两名容器化 Worker 完成预热并注册不同的启动 UUID，Platform 健康查询返回 serving。第一次尝试冻结时，本轮临时库还运行开发中间版本的过程，拒绝了冻结，交接记录停在 COPYING。补齐最终过程和兼容字段后，沿原号 demo-101 继续，在 Tick 1689 依据源冻结证据激活 epoch 2。随后替换已排空的源实例，以 popengine-phase5-r2 注册并接管同一场，roll-101 在 Tick 13105 激活 epoch 3。这次滚动更换了容器实例和发布配置，沿用同一镜像。

Loki 按 demo-101 检索到 112 行，包括激活记录。Tempo 从交接追踪号 `8b4cf129f92c555abbf805b2aaa68f1c` 读回 13 种跨度，包括源冻结、恢复、数据库提交和目标激活。Prometheus 三个业务抓取目标均为 up，查询取得检查点计数及四条队列年龄序列。Grafana 健康端点返回数据库 ok。

MySQL 8.0.44 演练从 `pop-bin.000003:1094` 恢复到 `2171`，保留两个样例 Space 并排除边界后写入的第三个。可选 Redis 集群报告 3 个主节点和 16,384 个可用槽位，RabbitMQ 通过 5672 监听检查。Helm 3.17.3 已渲染四个角色的 12 个资源并核对配置和制品覆盖参数。Kubernetes 实际安装、节点故障域和 kubectl 滚动脚本尚待在目标集群验证。
