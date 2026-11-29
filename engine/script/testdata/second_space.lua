-- 第二场将 X 正向输入映射到 Z 方向。Z 输入暂存一次位移后主动终止规则。
local ctx = ...
if ctx.space_id ~= '102' or ctx.config_id ~= '12' or ctx.ruleset_id ~= '2'
   or ctx.step_meters ~= 2 then
  ctx.abort()
end
if ctx.input_x > 0 then
  ctx.move(0, ctx.step_meters)
else
  ctx.move(ctx.step_meters, 0)
  ctx.abort()
end
