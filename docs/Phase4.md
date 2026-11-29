# 第四阶段 · 场景运行库、地图资源与观察者复制

本方案说明 GameWorker 怎样将一条控制输入变成可查询、可复制的权威位姿，以及如何用无界面驱动复现跨格移动、绕墙、规则隔离和基线恢复。

## 从输入到可见位姿

1. **场景装配。** Worker 从每个 Space 的 `scene` 段读取烘焙地图、规则配置包、Lua 文件、视野半径和出生点。路径相对于进程配置文件。地图与配置的资源 ID 必须一致，出生点必须在导航面上。每场持有自己的规则上下文和 Grid，共用分片的场景借用同一 Lua VM。省略 `scene` 时仍支持原有的空载 Space 和进程内模拟工厂。 [装配入口](../services/game_worker.cc) · [样例配置](../tests/fixtures/scene/courtyard_worker.yaml)
2. **采纳输入。** 分片在固定的 50 ms 步长上采纳控制状态。回环样例中，`x`、`X`、`z`、`Z` 分别表示向正负 X、Z 轴持续移动，`0` 使输入停止，`n` 后跟两个无符号字节表示 X、Z 目标坐标（米）。样例移动规则从配置包读取本步许可距离。输入的 `APPLIED` 回执对应采纳和发布的 Tick，查询结果在后续提交窗口可见。 [场景模拟](../engine/scene/map_simulation.cc)
3. **后台查询与提交。** 计算线程持有不可变地图和独立的起点、目标、步长快照。Jolt 检查候选线段是否穿墙。寻路输入先由 Detour 取得绕障折线，再检查本步可达线段。结果带回 Space、承载代次、Tick、阶段、实体代次、状态版本和资源版本。只有当前提交窗口中的匹配结果能改变位姿与 Grid。跨格保留实体身份和承载者。 [分片提交](../engine/scene/scene_shard.cc) · [空间查询](../engine/spatial/spatial_map.cc)
4. **发布观察视图。** 分片在同一提交点发布运行统计和不可变空间索引。遇到位姿或绑定改变，写入方为该步生成独立副本。读者在锁外按已认证绑定的当前位置查询半径内的实体。同代换会话保留位置，实体标识进入新代后回到出生点，旧绑定读不到新视图。 [观察者接口](../engine/scene/observer_view.h)
5. **按连接复制。** 无界面观察连接按需采样，Gateway 经独立 mTLS 状态通道向 Worker 读取上述视图。每个实体构成一个可放入单帧的独立复制块。首次进入和重新进入视野时发送可靠完整基线，离开时发送可靠移除。收到安装确认后发送相对该基线的位姿增量。未知基线触发重建，接收端保留已安装状态。旧生命周期、旧可见代次和过期增量不能覆盖新状态。 [复制实现](../engine/net/observer_replication.cc) · [样例协议](../proto/realtime.proto)

## 地图与规则资源

样例院落为 16 × 12 米，水平格边长 2 米，墙体覆盖 X 为 6 至 8 米、Z 为 4 至 8 米的区域。离线工具 `spatial_bake` 将带版本的格图交给 Recast 生成导航多边形，与墙体几何一起保存。Worker 启动时建立只读 Jolt 静态形状和 Detour 网格。方向输入验收静态墙体与点位移。后续阶段用测试规则验证角色间阻挡、滑动与规则提交。[地图源文件](../tests/fixtures/scene/courtyard.yaml) · [烘焙工具](../engine/spatial/bake.cc)

玩法配置由 Protobuf 编译为二进制，包含规则、配置、地图资源版本和每步移动上限。样例采用每 Tick 1 米。Lua 回调只能通过宿主交付本次位移及暂存状态。异常、指令超限、分配超限或越界位移会丢弃本次修改。同一 Space 后续调用从上次成功状态继续。 [配置定义](../engine/script/rule_config.proto) · [Lua 宿主](../engine/script/space_rules.cc)

现有样例输入、执行回执和统计查询继续沿用原消息号和字段含义。复制采样使用新增消息类型，只有显式装配回环凭据的 Gateway 才开放样例入口。

样例观察连接的预算为 256 个实体块，尚待确认的移除占用相应名额。一次采样最多访问 1024 项，每个格和每个候选各计一项。超出工作量或可见块预算时返回繁忙，观察连接保留原有视图。该预算服务于本阶段隔离驱动，普通状态按 10 Hz 分档调度、多人战斗负载和容量验收各有后续里程碑。 [开发阶段与依赖](../DevelopPlan.md)

## 构建与验收

沿用根目录 README 的 Linux 工具链。vcpkg 清单增加 Jolt 和 RecastNavigation。启用 `BUILD_TESTING` 后，默认构建会把地图、两套规则和样例 Worker 配置放入 `build/linux-gcc/tests/fixtures/scene/`。单独生成这些文件时，可运行 `cmake --build --preset linux-gcc --target scene_fixtures`。

```bash
export VCPKG_ROOT="$HOME/tools/vcpkg"
cmake --preset linux-gcc -DBUILD_TESTING=ON
cmake --build --preset linux-gcc
ctest --preset linux-gcc -R '^(SpatialQueries|SceneMapCommit|LuaSpaceRules|SpaceRuleBinding|SceneReplication)$' --output-on-failure
```

运行 `build/linux-gcc/game_worker --config build/linux-gcc/tests/fixtures/scene/courtyard_worker.yaml` 可以启动预置两名实体的离线 Worker。运行 `SceneReplication` 会生成独立的临时身份与回环端点，启动实际 Worker 和 Gateway，通过协议入口产生移动并读取位姿。 [无界面协议驱动](../tests/replication_integration.py)

| 用例 | 可观察结果 |
| --- | --- |
| SpatialQueries | 实体跨格后旧格移除、新格包含该实体，相邻观察者仍能看到它。Jolt 在 X=6 命中墙体，Detour 折线各段避开同一面墙。 |
| SceneMapCommit | 人为投递过期资源版本，位姿保持原值。正确结果通过 Scene 提交，实体停在墙前，随后逐 Tick 沿导航折线到达墙后目标。身份换代后旧观察绑定失效。 |
| LuaSpaceRules | 同 VM 的两个上下文使用各自的规则和步长。报错、越界及指令、内存超预算均不能留下部分修改。 |
| SpaceRuleBinding | 两个样例 Space 共用实际 Worker 分片，分别使用各自的规则包，并通过已发布位姿核对规则失败与下一次有效移动。 |
| SceneReplication | 观察连接独立安装、确认、重建基线，实际移动触发增量、离开与再次进入，重放旧报文保留新状态。 |

2026-11-27 在 Ubuntu 22.04 的既有 `linux-gcc` 目录编译了四个服务进程，使用 Jolt 5.6.0、RecastNavigation 1.6.0。上述五项验收和六项运行时、网络、进程生命周期回归均通过。补上空间查询工作量预算后，针对受影响路径复跑四项，全部通过。最后一次网络用例中，Space 101 在 Tick 9 采纳输入，观察者安装重建基线 11，在 Tick 15 移除离开视野的实体，在 Tick 25 重新建立其可见代次。TCP/TLS 覆盖完整复制流程，QUIC 可靠流实测了新连接的完整基线。

下一阶段在这些可发布的样例状态上接入多 Worker 放置、检查点、整场交接、故障接管与部署。
