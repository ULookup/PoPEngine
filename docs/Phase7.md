# 第七阶段 · 权威战斗与规则执行

本文说明游戏项目如何为一个 Space 装配战斗规则，以及客户端如何提交动作、读取权威结果和纠正预测。

## 装配地图与规则

沿用地图配置中的 `map_file`、`rules_file` 和 `rule_config_file`。在版本化的 `MovementConfig` 内添加 `combat`，指定角色的初始生命、临时资源、碰撞半径和动态阻挡开关。游戏为每个动作分配编号、优先级、查询类型、射程或半径，并可指定前摇和冷却的 Tick 数。地图资源、脚本与配置在 Space 上绑定。院落的动作编号、数值和脚本由测试显式加载。[配置定义](../engine/script/rule_config.proto) · [院落配置](../tests/fixtures/scene/combat.textproto) · [游戏脚本示例](../tests/fixtures/scene/combat.lua)

移动回调可以提交水平位移，也可以通过 `ctx.navigate(x, z)` 给出地图中的绝对目的地。Detour 在计算线程上查询路径。Scene 核对任务身份、本步起点和当前目的地后，将可用的下一段路径交给本步的阻挡求解。

战斗回调可读取施法者本步移动完成后的位置、瞄准方向和与所请求生命周期匹配的目标位置。`ctx.wall` 查询线段上的首次静态遮挡，`ctx.sweep` 查询给定半径沿线段与地图或移动角色的首次接触。两者合计每次回调至多调用 4 次。发生查询超额、查询不完整或脚本异常时，宿主丢弃本次暂存的脚本状态与效果。游戏脚本可以依据查到的目标身份和接触先后决定提交什么效果。[Lua 只读查询](../engine/script/space_rules.cc) · [完整战斗场景用例](../tests/combat_scene_test.cc)

## 同一 Tick 如何裁定

1. Scene 核对承载代次和会话绑定，分别采纳连续控制和离散动作。有效的晚到指令按服务器实际受理的步处理，战斗历史查询窗口为 0 Tick。
2. 场景收齐各角色的运动意图，与地图障碍、其他角色共同求首次接触。角色相遇时沿允许方向继续移动。更新本地 Grid 后，瞬发与范围查询可读取本步移动完成时的位置和遮挡。
3. 同一战斗阶段按游戏包中的优先级执行，较小值先执行。同优先级按施法者实体号和请求号排序。Lua 先暂存整组消耗、效果和脚本状态，Scene 校验成功后提交。前摇、冷却和闪避以服务器 Tick 计时。范围效果在生效步重新选择目标。
4. 弹体从发射位置开始，在下一模拟步沿本步行程扫过相交的本地格。它和移动目标在统一的步内时间上求接触，按最先接触的实体或掩体结束非穿透弹道。判断使用完整场景状态，观察者的可见数量仅影响网络复制。
5. Scene 发布本步的位姿、生命与本人资源，随后回送动作处理结果。`APPLIED` 确认动作已经受理并提交。弹体是否命中、范围效果作用于谁，要看对应生效步的权威状态。[有序裁定](../engine/scene/combat_space.cc) · [公网动作和复制语义](Phase2.md#战斗动作与位姿校正)

## 重试、重连与接管

客户端在同一实体生命周期内递增分配离散请求号，重试沿用原号、动作和目标。Scene 保留以最大已处理请求号为上界的 128 个号码范围。同号同参数返回首次结果及其 Tick，同号异参被拒绝，窗口外的旧号返回 `STALE`。重连更换会话后，角色保留动作请求水位，连续控制使用新会话的输入序列。[动作与回执](../proto/realtime.proto)

战斗地图使用私有检查点 Schema 2，保存实体生命、资源、闪避与冷却、去重水位，以及仍在前摇或飞行中的效果。已经受理的效果携带受理时的查询参数和效果数值。纯移动地图继续使用 Schema 1。启用战斗前须先升级 Gateway 和全部候选承载 Worker。存活场景的规则热更须保持运行态 Schema 兼容。[检查点格式](../engine/scene/space_checkpoint.proto) · [恢复校验](../engine/scene/combat_checkpoint.cc)

## 复现验收

沿用阶段六的 Linux 构建环境，开启正式会话与测试资源。以下用例分别使用显式推进的场景时钟、真实几何和脚本宿主，以及正式认证后的两个无界面网络客户端。

```bash
cmake --preset linux-gcc -DPOP_BUILD_SESSIONS=ON -DBUILD_TESTING=ON
cmake --build --preset linux-gcc
ctest --preset linux-gcc -R '^(CombatScene|SceneMapCommit|SpatialQueries|LuaSpaceRules|SessionAdmission)$' --output-on-failure
```

- `CombatScene` 在真实 Scene 邮箱安排两条同 Tick 动作，分别验证换规则改变结果以及相同规则的稳定次序。其他场景覆盖进入掩体、范围目标移出、动态阻挡与跨格击退、运动中的目标和在途弹体恢复。[显式 Tick 验收](../tests/combat_scene_test.cc)
- `SpatialQueries`、`SceneMapCommit` 和 `LuaSpaceRules` 分别检查地图体积扫掠、脚本导航绕墙、规则提交及异常回滚。[空间查询](../tests/spatial_test.cc) · [地图提交](../tests/map_commit_test.cc) · [规则宿主](../tests/space_rules_test.cc)
- `SessionAdmission` 从真实账号、票据和席位进入同一场景，通过 QUIC 和 TCP/TLS 检查动作回执、双方生命、本人资源、重试和跨网关重连。驱动从已安装位姿及最后处理的输入序号纠偏，并在远端两个带 Tick 的采样间插值。[联机入口](../tests/session_admission.py) · [战斗客户端断言](../tests/combat_client.py)

2026-12-06 在 Linux 的 `linux-gcc` 构建目录编译了四个进程。11 项相关 CTest 全部通过，共 54.10 秒。双端用例在 Space 101 操作实体 501 和 502，动作 101 的权威提交步为 86，跨网关重连后重试取得同一结果。原连接输入返回 `STALE`，席位仍为 2。本人输入序号 2 在 Tick 97 得到校正，远端驱动在 Tick 92 和 94 两份采样之间插值。

随后在 `CombatScene` 加入了导航任务回投与规则热更同时发生的场景。新包把单步位移上限从 1 米调为 0.25 米，切换后的移动遵守新上限并继续向目的地行进。重新编译并运行该用例通过。实际验证范围为服务端和无界面协议驱动，渲染客户端与容量目标按后续里程碑验收。
