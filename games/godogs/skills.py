"""从与 Unity 共用的招式表装配 PoPEngine 的 Action 配置和受限 Lua 效果。"""

import csv
from pathlib import Path
import subprocess


def install_skills(engine: Path, root: Path, moves: Path, version: int):
    """一张表同时产生每种装备分支、连击和二次接触。只允许已知的动作号。"""
    actions = []
    effects = []
    seen = set()
    with moves.open(encoding="utf-8-sig", newline="") as stream:
        rows = csv.reader(stream)
        next(rows)
        for row in rows:
            if not row:
                continue
            op, kind, impact, duration, commit, damage, follow = map(int, row[:7])
            if op not in (30, 31, 40, 41, 42, 43, 44, 45, 50, 51) or not 0 <= kind < 100:
                raise ValueError("Invalid skill or equipment family")
            area = op in (50, 51)
            radius = float(row[8])
            second = int(row[12]) if area else 0
            cost = int(row[11]) if area else 30 if op == 41 else 0
            if op == 43:
                cost = (25, 15, 25)[kind]
            # 每个变体只在真实需要时注册，第二段时点相对同一次起手。
            variants = [(0, impact, damage, cost, radius)]
            if op in (30, 40):
                variants.append((1, impact, follow, cost, radius))
            if second:
                variants.append((2, second, follow, 0, float(row[13])))
            if op == 43 and kind == 0:
                variants.append((3, impact, damage, 30, radius))
            for variant, delay, amount, price, reach in variants:
                action = (op * 100 + kind) * 10 + variant
                if action in seen or delay < 0 or duration <= delay or delay % 50 or duration % 50:
                    raise ValueError(f"Duplicate skill or unsupported tick timing {action}")
                seen.add(action)
                query = "AREA" if op in (30, 40, 41, 42, 50, 51) else "SELF"
                actions.append(f"actions {{ action_id:{action} query:{query} "
                               f"delay_ticks:{delay // 50} cooldown_ticks:{duration // 50} "
                               f"radius_meters:{reach} }}")
                effects.append(f'if ctx.action_id == "{action}" then '
                               f'ctx.effect({price}, {-amount}, 0, 0) return end')
    if not actions:
        raise ValueError("Godogs requires combat rules")
    script = root / "skills.lua"
    rules = root / "skills.pb"
    script.write_text("-- 由 CombatMoves.csv 生成，每次受理只产生一组效果。\n"
                      "local ctx = ...\n" + "\n".join(effects) + "\n", encoding="utf-8")
    config = (f"ruleset_id:2 config_id:3 resource_id:{version} step_meters:0.175 "
              "combat { health:100 resource:100 body_radius_meters:0.30 "
              + " ".join(actions) + " }")
    rules.write_bytes(subprocess.run(
        ["protoc", "--encode=pop.rules.MovementConfig", "rule_config.proto"],
        cwd=engine / "engine/script", check=True, stdout=subprocess.PIPE,
        input=config.encode()).stdout)
    return rules, script
