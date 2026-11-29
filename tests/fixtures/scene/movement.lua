-- 样例移动规则。方向来自本场实体的当前输入，回调结束后宿主统一校验并提交。
local ctx = ...
local length = (ctx.input_x ^ 2 + ctx.input_z ^ 2) ^ 0.5
local step = ctx.step_meters
if length > 1 then
  step = step / length
end
ctx.move(ctx.input_x * step, ctx.input_z * step)
ctx.set_state(ctx.state + 1)
