-- 院落测试规则。动作编号、消耗、效果与导航目的地均由此测试游戏定义。
local ctx = ...
if ctx.mode == "move" then
  if ctx.input_z < 0 then
    ctx.navigate(10, 5)
  else
    local length = (ctx.input_x ^ 2 + ctx.input_z ^ 2) ^ 0.5
    local scale = ctx.step_meters
    if length > 1 then scale = scale / length end
    ctx.move(ctx.input_x * scale, ctx.input_z * scale)
  end
  return
end

-- 这套测试规则中，生命归零的角色停止施法。
if ctx.health <= 0 then ctx.abort() end
ctx.set_state(ctx.state + 1)
if ctx.action_id == "1" then
  ctx.reward_to(ctx.entity_id, ctx.entity_generation)
  ctx.effect(4, -10, 0, 0)
elseif ctx.action_id == "2" then
  ctx.effect(2, 0, 0, 1)
elseif ctx.action_id == "3" or ctx.action_id == "7" or ctx.action_id == "8" then
  ctx.effect(3, -12, 0, 0)
elseif ctx.action_id == "4" then
  if ctx.target_id then ctx.reward_to(ctx.target_id, ctx.target_generation) end
  ctx.effect(5, -15, 0, 0)
elseif ctx.action_id == "5" then
  ctx.effect(1, -1, 3, 0)
elseif ctx.action_id == "10" then
  -- 留出前摇，使真实远端观察者能在范围效果生效前收到可靠预警。
  ctx.effect(0, -1, 0, 0)
elseif ctx.action_id == "6" then
  ctx.effect(9, -20, 0, 0)
  ctx.abort()
elseif ctx.action_id == "9" then
  -- 以观测者自身为计分目标，命中查询结果可单独从其生命变化核对。
  local a, b = ctx.source, ctx.target
  if not b then ctx.abort() end
  local wall = ctx.wall(a.x, a.y, a.z, b.x, b.y, b.z)
  local hit = ctx.sweep(a.x, a.y, a.z, b.x, b.y, b.z, 0.1)
  if wall and hit and hit.entity_id == "0" then
    ctx.effect(0, -1, 0, 0)
  elseif not wall and hit and hit.entity_id == ctx.target_id and
         hit.generation == ctx.target_generation then
    ctx.effect(0, -9, 0, 0)
  else
    ctx.effect(0, 0, 0, 0)
  end
end
