// VehicleScene 的同刻裁定。先冻结几何、资源与资格，再一次性提交本批变化。

  // 同一段的候选先完成遮挡、护甲和整段反制，未确定前不扣除任一目标的生命。
  struct ContactChange {
    ContactTarget m_target;  // 结算前目标身份与位置。
    int m_damage;            // 最终实际分得的损血量。
    int m_pressure;          // 试算前为所需体力，分配后为实际消耗。
    int m_guard = 0;         // 0 命中，1 全挡，2 部分，3 破防，4 反制，5 闪避。
    int m_theoretical = 0;   // 减伤后、分配剩余生命前的伤害。
    int m_hp = 0;            // 该次贡献在有序分配后的剩余生命。
    bool m_lethal = false;   // 每次生命只有一个击杀贡献。
  };

  // 等待几何结果的动作只记批内下标。追加下一招引发扩容时下标仍有效。
  struct PendingContact {
    std::size_t m_strike;  // 在本毫秒裁定列表中的位置，早于受理顺序排序。
    int m_damage;          // 本段技能按蓄势和武器分支调整后的伤害。
    int m_pressure;        // 防守前的体力需求。
  };

  // 只修改施法者的临时副本。冻结每招的形状和所有目标，不移交角色写权。
  std::optional<PendingContact> prepareContacts(
      const auto& frame, Id id, Job& job, const wire::MiningRequest& req,
      const CombatSpace& combat, ContactBatch& checks, std::size_t index) {
    const auto& actors = frame.m_actors;
    const auto& actor = actors.at(id);
    const auto origin = actor.m_position;
    auto& v = job.m_view;
    auto& c = job.m_combat;
    const auto now = m_sceneTime;
    const bool ranged = req.op() == 42;
    const bool charge = ranged && v.hand_kind() == 9;
    if (charge) {
      const float length = std::hypot(req.hit_x(),req.hit_y());
      v.set_dir_x(req.hit_x()/length);
      v.set_dir_z(req.hit_y()/length);
      v.set_aim_pitch(req.aim_pitch());
      v.set_duration_ms(Remaining(now, c.m_begin) + 550);
      job.m_nextStrike = now + Milliseconds(550);
    }
    auto move = c.m_move;
    const bool area = AreaMove(req.op());
    if (area && c.m_skill.following()) {
      move.m_damage = move.m_secondDamage;
      move.m_range = move.m_secondRange;
      move.m_halfArc = move.m_secondArc;
    }
    if (req.op() == 41) {
      // 最早释放后仍可继续等时机。计时从服务端实际释放重新计算收势。
      c.payCharge(now);
      const auto elapsed = Remaining(now, c.m_begin);
      const auto recovery = move.m_duration - move.m_impact;
      v.set_impact_ms(elapsed);
      v.set_duration_ms(elapsed + recovery);
      job.m_nextStrike = now + Milliseconds(recovery);
      if (v.hand_kind() == 6) c.m_forwardSteps = 4;
    }
    if (!ranged && v.focused()) {
      // 纵击覆盖更窄，但前端更远，适合追击。
      move.m_range += .35f;
    }
    if (charge) move.m_damage += std::min(25, std::max(0, (Remaining(now,c.m_begin)-400)/32));
    if (ranged) {
      const int recover = ApplyPassives(CombatTrigger::OnShot, c.m_attributes).m_recoveryMs;
      if (now - c.m_lastShot > Milliseconds(recover)) c.m_amplitude = 0;
      c.m_lastShot = now;
      const float spread = (c.m_moving ? 1.1f : 0.f) + .35f * c.m_amplitude;
      c.m_amplitude = std::min(5,c.m_amplitude+1);
      if (move.m_halfArc == 0 && spread > 0) {
        const float angle = (std::atan2(v.dir_x(),v.dir_z()) +
          std::sin(std::chrono::duration_cast<Milliseconds>(now.time_since_epoch()).count() * .073) *
          yard::DEG * spread * (v.focused() ? .25f : 1.f));
        v.set_dir_x(std::sin(angle));
        v.set_dir_z(std::cos(angle));
      }
    }
    Position start = origin;
    start.m_y += actor.m_foot.m_flags & 4 ? .90f : 1.32f;
    // 扇形沿用前向夹角。裂地检查剑身到落点以及落点到各目标的两段通路。
    Position center = origin;
    float extent = move.m_range;
    const bool slam = area && move.m_offset > 0;
    const bool thrust = area && move.m_halfWidth > 0;
    float span = 0, drift = 0;
    if (slam) {
      center.m_x += v.dir_x() * move.m_offset;
      center.m_z += v.dir_z() * move.m_offset;
      center.m_y = ground(center.m_z) + .15f;
      if (!clearsScene(start, center)) return {};
      start = center;
    } else if (thrust) {
      // 断水以实际起步点和跟步后的剑尖连成中线，宽度垂直于出招朝向。
      const float dx = origin.m_x - c.m_areaStart.m_x;
      const float dz = origin.m_z - c.m_areaStart.m_z;
      span = dx*v.dir_x() + dz*v.dir_z() + move.m_range;
      drift = dx*v.dir_z() - dz*v.dir_x();
      if (span <= 0) return {};
      center.m_x = std::midpoint(c.m_areaStart.m_x, origin.m_x + v.dir_x()*move.m_range);
      center.m_z = std::midpoint(c.m_areaStart.m_z, origin.m_z + v.dir_z()*move.m_range);
      extent = .5f * std::hypot(span, drift) + move.m_halfWidth;
    }
    const auto& cast = c.m_skill.current();
    checks.begin({origin, center, start, v.dir_x(), v.dir_z(), move.m_range,
                  move.m_halfArc * yard::DEG, v.aim_pitch() * yard::DEG,
                  span, drift, move.m_halfWidth, slam, ranged});
    for (Id other : combat.contactCandidates(cast, center, extent)) {
      if (other == id || seat(other) || !m_jobs.contains(other)) continue;
      const auto& target = actors.at(other);
      const auto& their = m_jobs.at(other);
      if (target.m_foot.m_control >= 2 || target.m_position.m_z <= CITY ||
          their.m_view.dead() || !their.m_view.life_id() ||
          m_escort.allied(id, other))
        continue;
      const bool crouch = target.m_foot.m_flags & 4;
      checks.add({other, their.m_view.life_id(), target.m_position, .36f,
                  crouch ? 1.22f : 1.80f, crouch ? .78f : 1.04f, false});
    }
    for (const auto& [other, at] : m_hunt.targets()) {
      if (at.m_z <= CITY) continue;
      const bool elite = m_hunt.kind(other) >= 3;
      const float height = elite ? 1.75f : 1.10f;
      checks.add({other, m_hunt.life(other), at, elite ? .71f : .49f, height,
                  .63f * height, true});
    }
    return PendingContact{index, move.m_damage, move.m_pressure};
  }

  // 预警时锁定本次落点、生命和顺序。用于命中的目标在到点时才选择。
  struct Warning {
    Id m_order;             // 玩家与怪物共用受理顺序。
    wire::Beast m_body;     // 预警时的攻击起点和范围。
    bool m_ranged;          // 远程范围不可挡。
    TimePoint m_due;        // 本场预定接触毫秒。
    CombatSlot m_slot;      // 预警时一次预留。
    wire::CombatEvent m_notice;  // 同一次预警和命中使用同一原号。
  };
  std::map<Id, Warning> m_warnings;  // 每只存活怪物最多一个预警。

  // 没有可交付额度时怪物不开始攻击，后续固定步可以重新选敌。
  bool warn(const wire::Beast& beast, bool ranged, TimePoint due) {
    CombatSlot slot;
    if (!slot || !slot.healthy()) return false;
    const Id order = ++m_acceptOrder;
    wire::CombatEvent notice;
    notice.set_actor_id(beast.entity_id());
    notice.set_life_id(beast.life_id());
    notice.set_space_id(m_space);
    notice.set_owner_epoch(m_worldEpoch);
    notice.set_root_id(order);
    notice.set_op(-2);
    notice.set_segment(1);
    notice.set_stage(5);
    notice.set_start_ms(SceneMillis(m_sceneTime));
    notice.set_due_ms(SceneMillis(due));
    notice.set_next_ms(SceneMillis(due));
    notice.set_actual_ms(SceneMillis(Clock::now()));
    notice.set_movement_tick(m_sceneTick);
    notice.set_x(beast.target_x());
    notice.set_z(beast.target_z());
    notice.set_radius(beast.radius());
    notice.set_dir_x(beast.dir_x());
    notice.set_dir_z(beast.dir_z());
    notice.set_combo(ranged ? 3 : 2);
    m_warnings.insert_or_assign(beast.entity_id(),
        Warning{order, beast, ranged, due, std::move(slot), notice});
    m_events.push_back(std::move(notice));
    return true;
  }

  // 本次预定接触的局部结果。场景裁定前不可用它改动另一名参与者。
  struct Strike {
    Id m_order = 0;                     // 只解决同刻资源争用。
    Id m_id = 0;                        // 出手者或怪物。
    Id m_parried = 0;                   // 令整段失效的反制者。
    int m_loadedBefore = 0;             // 本次扣弹或装填前的弹仓数。
    Position m_origin{};                // 接触前脚底位置。
    bool m_world = false;               // 怪物预警接触。
    bool m_ranged = false;              // 射击或怪物范围攻击。
    bool m_multi = false;               // 保留所有范围内合法目标。
    bool m_reliable = false;            // 存在需恢复的事实。
    std::optional<CombatSlot> m_slot;   // 从起手预留中领取。
    wire::MiningRequest m_req;          // 本段稳定原单。
    wire::CombatEvent m_event;          // 包含发起者起手、位置与本段时刻。
    wire::MiningReply m_out;            // 完成后只向发起者返回的结果。
    std::vector<ContactChange> m_hits;  // 候选经统一防守计算后成为命中。
    CombatState m_motion{};             // 位移、释放姿态与枪口回稳的候选值。
    wire::MiningActor m_pose;           // 结算前的公开动作和装备。
    TimePoint m_recovery{};             // 实际释放起重算的收势截止。
    EscortChanges m_escort;             // 仅终结人生成对应合同变化。
    std::string m_bounty;               // 本批至多一个决定携带委托变化。
  };

  // 对移动步或步间到期的怪物按同一只读姿态精筛，使用原本的 1.65 米高度。
  void collectWarnings(auto& frame, bool allow, std::vector<Strike>& batch) {
    for (auto it = m_warnings.begin(); it != m_warnings.end();) {
      auto& w = it->second;
      const auto& b = w.m_body;
      const Id beast = b.entity_id();
      const bool alive = m_hunt.life(beast) == b.life_id() && m_hunt.health(beast);
      if (alive && allow && w.m_slot.healthy() && w.m_due > m_sceneTime) {
        ++it;
        continue;
      }
      if (alive) m_hunt.recoverAttack(beast, b.life_id(), m_sceneTime);
      if (!allow || !alive || !w.m_slot.healthy()) {
        auto notice = w.m_notice;
        notice.set_stage(3);
        notice.set_actual_ms(SceneMillis(Clock::now()));
        notice.set_movement_tick(m_sceneTick);
        notice.mutable_result()->set_reason(alive ? "本次攻击无法记录，已中止" :
                                                  "怪物本次生命已结束");
        m_events.push_back(std::move(notice));
        it = m_warnings.erase(it);
        continue;
      }
      auto& strike = batch.emplace_back();
      strike.m_world = strike.m_multi = true;
      strike.m_ranged = w.m_ranged;
      strike.m_id = beast;
      strike.m_order = w.m_order;
      strike.m_origin = {b.x(), b.y(), b.z()};
      strike.m_event = w.m_notice;
      strike.m_event.set_stage(2);
      strike.m_event.set_actual_ms(SceneMillis(Clock::now()));
      strike.m_event.set_movement_tick(m_sceneTick);
      strike.m_req.set_request_id(w.m_notice.root_id());
      strike.m_req.set_op(-2);
      strike.m_req.set_life_id(b.life_id());
      strike.m_slot.emplace(std::move(w.m_slot));
      const Position center{b.target_x(), 4.6f, b.target_z()};
      auto near = frame.grid().candidates(center, b.radius(), 2 * frame.m_actors.size());
      if (!near) throw std::logic_error("incomplete hunt contact query");
      for (Id id : *near) {
        const auto& actor = frame.m_actors.at(id);
        const auto p = actor.m_position;
        if (!m_jobs.contains(id) || m_jobs.at(id).m_view.hp() <= 0 ||
            seat(id) || actor.m_foot.m_control >= 2 || p.m_z <= CITY ||
            !Within(p, center, b.radius()) || std::abs(p.m_y - 4.6f) > 1.65f ||
            !unobstructed(strike.m_origin, p)) continue;
        const auto& v = m_jobs.at(id).m_view;
        const int base = b.kind() >= 3 ? (w.m_ranged ? 30 : 22) :
                         b.kind() == 2 ? 16 : 12;
        strike.m_hits.push_back({{id, v.life_id(), p, 0, 0, 0, false},
                                 base, b.kind() >= 3 ? 32 : 18});
      }
      it = m_warnings.erase(it);
    }
  }

  // 临时副本承接蓄势松手方向、射击偏差和跟步状态，不复制其他角色或场景。
  void collectPlayers(const auto& frame, CombatSpace& combat,
                      std::vector<Strike>& batch) {
    ContactBatch checks;
    std::vector<PendingContact> pending;
    // 暂存和计算都限于本次调用。分片等待查询结束，期间道路和车辆不变。
    const auto resolve = [&] {
      if (pending.empty()) return;
      combat.resolveContacts(m_sceneTick, checks, [this](Position a, Position b) {
        return clearsScene(a, b);
      });
      for (std::size_t i = 0; i < pending.size(); ++i) {
        const auto& move = pending[i];
        auto& strike = batch[move.m_strike];
        const auto hits = checks.hits(i);
        strike.m_hits.reserve(hits.size());
        for (const auto& hit : hits)
          strike.m_hits.push_back({hit.m_target, move.m_damage, move.m_pressure});
        buildContactEvent(strike, m_jobs.at(strike.m_id));
      }
      checks.clear();
      pending.clear();
    };
    for (auto& [id, job] : m_jobs) {
      const auto& c = job.m_combat;
      if (!contactDue(job) || !frame.m_actors.contains(id)) continue;
      const int op = job.m_intent.op();
      if ((op == 42 && c.m_loaded <= 0) ||
          (op == 44 && (c.m_spare <= 0 || c.m_loaded >= c.m_capacity)) ||
          (op == 45 && (c.m_medicine <= 0 || job.m_view.hp() >= 100 ||
                        m_sceneTime < job.m_healUntil))) {
        interrupt(id, op == 42 ? "弹仓已空" : op == 44 ? "装填数量不足或弹仓已满" :
                  c.m_medicine <= 0 ? "没有恢复品" : job.m_view.hp() >= 100 ?
                  "生命已满" : "恢复间隔尚未结束");
        continue;
      }
      auto& strike = batch.emplace_back();
      strike.m_order = job.m_acceptOrder;
      strike.m_id = id;
      strike.m_req = SegmentIntent(job);
      strike.m_loadedBefore = c.m_loaded;
      strike.m_origin = frame.m_actors.at(id).m_position;
      strike.m_slot.emplace(std::move(job.m_slots.back()));
      job.m_slots.pop_back();
      strike.m_reliable = op == 42 || op == 44 || op == 45;
      strike.m_ranged = op == 42;
      strike.m_multi = AreaMove(op) || (job.m_view.hand_kind() == 5 &&
          !job.m_view.focused()) || job.m_view.hand_kind() == 10;
      Job candidate;
      candidate.m_view = job.m_view;
      candidate.m_combat = c;
      candidate.m_nextStrike = job.m_nextStrike;
      std::optional<PendingContact> query;
      if (StrikeMove(op)) {
        auto aim = strike.m_req;
        if (op == 42 && job.m_release.request_id()) {
          aim.set_hit_x(job.m_release.hit_x());
          aim.set_hit_y(job.m_release.hit_y());
          aim.set_aim_pitch(job.m_release.aim_pitch());
        }
        query = prepareContacts(frame, id, candidate, aim, combat, checks,
                                batch.size() - 1);
      }
      strike.m_pose = std::move(candidate.m_view);
      strike.m_motion = std::move(candidate.m_combat);
      strike.m_recovery = candidate.m_nextStrike;
      if (query) {
        pending.push_back(*query);
        if (checks.full()) resolve();
      } else {
        buildContactEvent(strike, job);
      }
    }
    resolve();
  }

  // 完成本段几何计算后取实际时刻。事件仍在统一分防、扣血后才发布。
  void buildContactEvent(Strike& strike, const Job& job) const {
    const auto& c = job.m_combat;
    strike.m_event = playerEvent(job, strike.m_req, 2, {});
    strike.m_event.set_dir_x(strike.m_pose.dir_x());
    strike.m_event.set_dir_z(strike.m_pose.dir_z());
    strike.m_event.set_end_ms(SceneMillis(strike.m_recovery));
    strike.m_event.set_stamina_before(static_cast<int>(c.m_attributes.m_stamina));
    if (Held(job)) {
      strike.m_event.set_related_input(job.m_release.movement_seq());
      strike.m_event.set_intent_seq(job.m_release.intent_seq());
    } else {
      strike.m_event.set_due_ms(SceneMillis(c.m_skill.due()));
    }
  }

  // 一条生命的全部受击只调用一次正式生命修改接口。
  struct Injury {
    int m_before = 0;          // 接触前生命。
    int m_lost = 0;            // 本批总失血。
    int m_pressure = 0;        // 本批防御耗体。
    bool m_broken = false;     // 本批是否破防。
    bool m_charging = false;   // 接触前的蓄势抗轻击，松手同刻仍然有效。
    bool m_pvp = false;        // 存在有效玩家接触。
    Strike* m_source = nullptr;  // 死亡归属或最高优先级的受击动作。
    int m_result = 0;            // 与来源一致的防御结论。
    int m_priority = -1;         // 死亡、破防、重击、普通受击、全挡。
  };

  // 共享反制和体力沿本场受理顺序消耗，同一时刻不会提前移除已成立的攻击。
  void allocate(std::vector<Strike>& batch, std::map<Id, Injury>& injuries,
                std::set<Id>& consumed) {
    for (auto& strike : batch) {
      auto& hits = strike.m_hits;
      const int op = strike.m_req.op();
      if (AreaMove(op) || op == 41) {
        for (const auto& change : hits) {
          const auto target = change.m_target;
          if (target.m_external || consumed.contains(target.m_id) ||
              !Countering(m_jobs.at(target.m_id), target.m_at,
                           strike.m_origin, m_sceneTime)) continue;
          consumed.insert(target.m_id);
          strike.m_parried = target.m_id;
          strike.m_event.set_source_id(target.m_id);
          hits.assign(1, ContactChange{target, 0, 0, 4, 0,
                                     m_jobs.at(target.m_id).m_view.hp()});
          break;
        }
        if (strike.m_parried) continue;
      }
      std::size_t kept = 0;
      for (auto& change : hits) {
        const auto& t = change.m_target;
        const Id id = t.m_id;
        const int health = t.m_external ? m_hunt.health(id) : m_jobs.at(id).m_view.hp();
        auto& injury = injuries[id];
        injury.m_before = health;
        if (t.m_external) {
          change.m_pressure = 0;
        } else {
          const auto& target = m_jobs.at(id);
          const auto& c = target.m_combat;
          injury.m_charging = target.m_view.attacking() && target.m_view.combat_op() == 41;
          const int left = static_cast<int>(c.m_attributes.m_stamina) - injury.m_pressure;
          const bool can_block = !consumed.contains(id) &&
              (strike.m_world ? !strike.m_ranged : strike.m_ranged);
          const auto defense = defendContact(id, t.m_at, strike.m_origin, change.m_damage,
              change.m_pressure, can_block, strike.m_ranged, m_sceneTime, left);
          change.m_damage = defense[0];
          change.m_pressure = defense[1];
          change.m_guard = defense[2];
          if (change.m_guard == 4) {
            change.m_guard = 5;
            change.m_hp = health;
            hits[kept++] = change;
            continue;
          }
          if (change.m_guard == 1 || change.m_guard == 3)
            consumed.insert(id);
          injury.m_pressure += change.m_pressure;
          injury.m_broken |= change.m_guard == 3;
          injury.m_pvp |= !strike.m_world;
        }
        change.m_theoretical = change.m_damage;
        change.m_damage = std::min(change.m_damage, health - injury.m_lost);
        injury.m_lost += change.m_damage;
        change.m_hp = health - injury.m_lost;
        change.m_lethal = change.m_damage > 0 && !change.m_hp;
        const int priority = change.m_lethal ? 6 : change.m_guard == 3 ? 5 :
            op == 41 || AreaMove(op) ? 4 : op == 30 || op == 40 ? 3 :
            change.m_damage ? 2 : 1;
        if (priority > injury.m_priority) {
          injury.m_source = &strike;
          injury.m_priority = priority;
          injury.m_result = change.m_guard + 1;
        }
        strike.m_reliable |= change.m_lethal ||
            (t.m_external && m_hunt.kind(id) == 3 && change.m_damage > 0) ||
            (strike.m_world && m_hunt.kind(strike.m_id) == 3 && change.m_pressure > 0);
        hits[kept++] = change;
        if (!strike.m_multi) break;
      }
      hits.resize(kept);
    }
  }

  // 成长队列等待期间按角色和武器类别合并最高分，不占用关键记录额度。
  struct PracticePending {
    Id m_account, m_epoch;     // 获得本次熟练度的账号和场景归属。
    EntityBinding m_binding;   // 结算时的角色，离场后仍可发布已成立的增长。
    Id m_instant;              // 本类最后计入的实际时间。
    std::string m_grants;      // 绝对分数，平台按最大值安装。
  };
  std::map<std::pair<Id, int>, PracticePending> m_growth;

  // 独立成长不参与互击存储组。
  void earnPractice(Job& job, EntityBinding binding, Id instant) {
    if (!CanPractice(job, instant)) return;
    std::string grants;
    Practice(job, instant, grants);
    const int family = std::min(job.m_view.hand_kind(), 7);
    m_growth.insert_or_assign(std::pair{binding.m_entity, family},
        PracticePending{job.m_account, job.m_epoch, binding, instant, std::move(grants)});
  }

  // 只在已有空位时发布。额度不足不改变任一攻击结果。
  void flushGrowth() {
    while (!m_growth.empty()) {
      auto it = m_growth.begin();
      const auto& pending = it->second;
      CombatSlot slot(true);
      if (!slot || !slot.healthy()) return;
      publishPractice(slot, pending, pending.m_binding, pending.m_instant,
                      pending.m_grants);
      m_growth.erase(it);
    }
  }

  // 同刻已成立的接触一律先完成资源和后段登记，再应用这轮收到的中断。
  void commitAction(Job& job, Strike& strike) {
    auto& v = job.m_view;
    auto& c = job.m_combat;
    const auto op = strike.m_req.op();
    const auto request = strike.m_req.request_id();
    v = strike.m_pose;
    c = strike.m_motion;
    job.m_nextStrike = strike.m_recovery;
    if (Held(job)) job.m_firstDue = m_sceneTime;
    if (op == 42) --c.m_loaded;
    if (op == 30 || op == 40) {
      c.m_previousKind = v.hand_kind();
      c.m_previousCombo = v.combo();
      c.m_lastLight = job.m_nextStrike;
    } else {
      c.m_previousCombo = 0;
    }
    if (c.m_skill.advance(strike.m_parried != 0)) {
      job.m_swingDuration = static_cast<int>(c.m_skill.current().delay().count());
      strike.m_event.set_next_ms(SceneMillis(c.m_skill.due()));
    } else {
      job.m_request = 0;
      v.set_attacking(false);
      job.m_slots.clear();
    }
    v.set_action(op);
    v.set_action_id(request);
    if (strike.m_parried) {
      const auto& defender = m_jobs.at(strike.m_parried);
      const auto source = defender.m_combat.m_buffs.get(CombatBuff::Counter).m_source;
      c.stagger(m_sceneTime, 700, 1100, true, source);
      c.m_forwardSteps = 0;
      c.m_sword = {};
      v.clear_combat_op();
      job.m_nextStrike = c.staggerEnd();
      strike.m_event.set_end_ms(SceneMillis(c.staggerEnd()));
      abandonBuffered(job, "前招被反制，取消接招", strike.m_parried);
      closeAction(job);
    }
  }

  // 先记录本次确实打中精英或防住精英的资格，之后才更新任一生命。
  void prepareParticipants(const auto& frame, std::vector<Strike>& batch, Id instant) {
    for (auto& strike : batch) {
      for (const auto& hit : strike.m_hits) {
        if (hit.m_guard >= 4) continue;
        const auto& t = hit.m_target;
        if (t.m_external && hit.m_theoretical > 0)
          m_hunt.qualify(t.m_id, strike.m_id, strike.m_req.life_id(), instant);
        if (strike.m_world && hit.m_pressure > 0)
          m_hunt.qualify(strike.m_id, t.m_id, t.m_life, instant);
        if (!strike.m_world) {
          auto& job = m_jobs.at(strike.m_id);
          if (!job.m_firstContact) {
            earnPractice(job, frame.m_actors.at(strike.m_id).m_binding, instant);
            job.m_firstContact = true;
          }
          if (!t.m_external) job.m_pvp = instant + 10000;
        }
        if (hit.m_pressure > 0)
          earnPractice(m_jobs.at(t.m_id), frame.m_actors.at(t.m_id).m_binding, instant);
      }
    }
  }

  // 先处理怪物生命和已确定的委托，再处理玩家死亡。接单人同步阵亡不撤回资格。
  void commitInjuries(auto& frame, CombatSpace& combat, Id instant,
                      std::map<Id, Injury>& injuries,
                      std::vector<Strike>& batch) {
    Strike* bounty = nullptr;
    for (auto& [id, injury] : injuries) {
      if (!injury.m_source || !m_hunt.life(id)) continue;
      auto& strike = *injury.m_source;
      auto damage = injury.m_lost;
      m_hunt.damage(id, strike.m_id, strike.m_req.request_id(), damage, instant,
                    strike.m_req.life_id(), frame.m_actors, m_sceneTime);
      if (m_hunt.kind(id) == 3) bounty = &strike;
      if (!m_hunt.health(id)) {
        // 先前生命已经死亡，立即收回未到期的攻击额度和预警。
        if (auto warning = m_warnings.find(id); warning != m_warnings.end()) {
          auto event = warning->second.m_notice;
          event.set_stage(3);
          event.set_end_ms(SceneMillis(m_sceneTime));
          event.set_actual_ms(SceneMillis(Clock::now()));
          event.set_movement_tick(m_sceneTick);
          event.set_source_id(strike.m_id);
          event.mutable_result()->set_reason("怪物本次生命已结束");
          m_events.push_back(std::move(event));
          m_warnings.erase(warning);
        }
      }
    }
    for (auto& [id, injury] : injuries) {
      if (!injury.m_source || m_hunt.life(id)) continue;
      auto& strike = *injury.m_source;
      const BuffSource source{strike.m_id, strike.m_req.request_id()};
      auto& victim = m_jobs.at(id);
      if (injury.m_pressure)
        applyPressure(victim, injury.m_pressure, injury.m_broken, source);
      auto amount = injury.m_lost;
      const int hp = applyDamage(frame.m_actors.at(id), combat, source, strike.m_origin,
          amount, injury.m_broken ? 4 : injury.m_result, strike.m_req.op(),
          injury.m_pvp ? instant + 10000 : 0, injury.m_charging);
      if (hp) continue;
      m_escort.end(id, 3, 0, frame.m_actors, m_jobs, instant, strike.m_escort);
      if (m_hunt.hunter() == id) {
        m_hunt.end(id, instant, true);
        bounty = &strike;
      }
    }
    if (!bounty && m_hunt.changed()) {
      // 接单人首次防住精英且本批无人击中精英时，资格跟随该次怪物原单。
      for (auto& source : batch) {
        if (source.m_world && source.m_reliable &&
            m_hunt.kind(source.m_id) == 3) {
          bounty = &source;
          break;
        }
      }
    }
    if (bounty && m_hunt.changed()) bounty->m_bounty = m_hunt.decision();
  }

  // 同刻受到伤害的恢复准备已被中断。失衡或死亡也不再执行尚未生效的装填。
  bool commitSupply(auto& frame, CombatSpace& combat, Strike& strike) {
    auto& job = m_jobs.at(strike.m_id);
    if (!job.m_view.attacking() || job.m_request != strike.m_req.request_id())
      return false;
    auto& c = job.m_combat;
    auto& v = job.m_view;
    const auto& actor = frame.m_actors.at(strike.m_id);
    v.set_attacking(false);
    v.set_action_id(job.m_request);
    v.set_action(strike.m_req.op());
    job.m_request = 0;
    if (strike.m_req.op() == 44) {
      const int reload = std::min(c.m_capacity - c.m_loaded, c.m_spare);
      c.m_loaded += reload;
      c.m_spare -= reload;
      strike.m_out.set_receipt_qty(reload);
    } else {
      const int before = v.hp();
      v.set_hp(combat.applyContact(actor.m_binding, 45, 100));
      const int actual = v.hp() - before;
      job.m_healedTotal += actual;
      job.m_healUntil = m_sceneTime + Milliseconds(5000);
      --c.m_medicine;
      strike.m_out.set_receipt_qty(actual);
    }
    return true;
  }

  // 每个目标保留理论伤害和本段得到的实际损血。多段回执不共用原单。
  static void describeStrike(Strike& strike, Id instant, SpaceId space) {
    auto& out = strike.m_out;
    const auto& req = strike.m_req;
    out.set_ok(1);
    out.set_space_id(space);
    out.set_op(req.op());
    out.set_request_id(req.request_id());
    out.set_parent_id(req.contract_id() ? req.contract_id() : req.parent_id());
    out.set_intent_seq(strike.m_event.intent_seq());
    out.set_receipt_id(req.request_id());
    out.set_receipt_op(req.op());
    out.set_receipt_at_ms(instant);
    out.set_market_time_ms(instant);
    for (const auto& change : strike.m_hits) {
      const auto& target = change.m_target;
      auto* hit = out.add_hits();
      hit->set_victim_id(target.m_id);
      hit->set_victim_life(target.m_life);
      hit->set_victim_hp(change.m_hp);
      hit->set_hit_result(change.m_guard + 1);
      hit->set_pressure(change.m_pressure);
      hit->set_damage(change.m_damage);
      hit->set_theoretical_damage(change.m_theoretical);
      hit->set_x(target.m_at.m_x);
      hit->set_z(target.m_at.m_z);
      if (out.hits_size() == 1 || (out.hit_result() == 6 && change.m_guard != 5)) {
        out.set_victim_id(target.m_id);
        out.set_victim_life(target.m_life);
        out.set_victim_hp(change.m_hp);
        out.set_damage(change.m_damage);
        out.set_hit_result(change.m_guard + 1);
        out.set_receipt_qty(change.m_damage);
      }
    }
    if (strike.m_parried) out.set_reason(req.op() == 41 ? "蓄势被反制" : "技能被反制");
    else if (out.hit_result() == 6) out.set_reason("目标已闪避");
    else if (strike.m_hits.empty() && (StrikeMove(req.op()) || strike.m_world))
      out.set_reason("未接触到有效目标");
  }

  // 同一生命仅致死贡献生成遗物事实，普通目标只出现在原始回执。
  std::string strikeFacts(const Strike& strike, Id instant) const {
    const auto& req = strike.m_req;
    const int op = req.op();
    std::string hits;
    for (const auto& hit : strike.m_hits) {
      const auto& t = hit.m_target;
      const int kind = t.m_external ? m_hunt.kind(t.m_id) : 0;
      if (!hit.m_lethal && !(kind == 3 && hit.m_damage > 0)) continue;
      if (!hits.empty()) hits += ',';
      hits += "{\"victim\":" + std::to_string(t.m_id) +
              ",\"vlife\":" + std::to_string(t.m_life) +
              ",\"kind\":" + std::to_string(kind) +
              ",\"actual_hp\":" + std::to_string(hit.m_hp) +
              ",\"result\":" + std::to_string(hit.m_guard + 1) +
              ",\"damage\":" + std::to_string(hit.m_damage) +
              ",\"hp\":" + std::to_string(hit.m_lethal ? 0 : 1) +
              ",\"vx\":" + std::to_string(t.m_at.m_x) +
              ",\"vz\":" + std::to_string(t.m_at.m_z) + "}";
    }
    return "{\"world\":1,\"instant\":" + std::to_string(instant) +
        ",\"life\":" + std::to_string(req.life_id()) +
        ",\"loaded_before\":" + std::to_string(strike.m_loadedBefore) +
        ",\"actual\":" + std::to_string(op == 44 || op == 45 ?
                                       strike.m_out.receipt_qty() : 0) +
        ",\"practice\":[],\"skill_root\":" + std::to_string(req.contract_id()) +
        ",\"dir_x\":" + std::to_string(strike.m_event.dir_x()) +
        ",\"dir_z\":" + std::to_string(strike.m_event.dir_z()) +
        ",\"pitch\":" + std::to_string(strike.m_pose.aim_pitch()) +
        ",\"contract\":0,\"remains\":0,\"x\":" + std::to_string(strike.m_origin.m_x) +
        ",\"z\":" + std::to_string(strike.m_origin.m_z) +
        ",\"hits\":[" + hits + "],\"actors\":[],\"hunt\":[]" +
        (StrikeMove(op) ? AttackReceipt(strike.m_out) : std::string{}) +
        strike.m_escort.facts() + strike.m_bounty + "}";
  }

  // 怪物伤亡与同批玩家原单共用一组交付，世界事件仍以场景归属提交。
  void recordWarning(Strike& strike, Id instant, CombatGroup& group) {
    std::string events, victims;
    for (const auto& hit : strike.m_hits) {
      const auto& t = hit.m_target;
      if (!hit.m_lethal && !(m_hunt.kind(strike.m_id) == 3 && hit.m_pressure)) continue;
      if (hit.m_lethal) {
        if (!victims.empty()) victims += ',';
        victims += "{\"id\":" + std::to_string(t.m_id) +
                   ",\"x\":" + std::to_string(t.m_at.m_x) +
                   ",\"z\":" + std::to_string(t.m_at.m_z) + "}";
      }
      if (!events.empty()) events += ',';
      events += "{\"id\":" + std::to_string(strike.m_id) +
          ",\"life\":" + std::to_string(strike.m_req.life_id()) +
          ",\"victim\":" + std::to_string(t.m_id) +
          ",\"vlife\":" + std::to_string(t.m_life) +
          ",\"damage\":" + std::to_string(hit.m_damage) +
          ",\"hp\":" + std::to_string(hit.m_lethal ? 0 : 1) +
          ",\"guard\":" + std::to_string(hit.m_guard + 1) +
          ",\"x\":" + std::to_string(strike.m_origin.m_x) +
          ",\"z\":" + std::to_string(strike.m_origin.m_z) + "}";
    }
    publishWorld(*strike.m_slot, instant, strike.m_escort, "[" + events + "]",
                 {}, victims, &group, strike.m_bounty);
  }

  // 只有候选、额度、生命和防守均确定后才能提交。每个预定毫秒形成一次裁定。
  void settleContacts(auto& frame, CombatSpace& combat, bool allow) {
    std::vector<Strike> batch;
    collectWarnings(frame, allow, batch);
    if (allow) collectPlayers(frame, combat, batch);
    if (batch.empty()) {
      if (allow) flushGrowth();
      return;
    }
    std::ranges::sort(batch, {}, &Strike::m_order);
    std::map<Id, Injury> injuries;
    std::set<Id> consumed;
    allocate(batch, injuries, consumed);
    // 计入本批后至此仍未更改出手姿态、减伤、生命或资产。任一预约失效
    // 都会终止本批，已承诺的关联决定不会出现只有一方继续扣血的情况。
    if (std::ranges::any_of(batch, [](const auto& strike) {
          return !strike.m_slot || !strike.m_slot->healthy();
        })) {
      for (auto& strike : batch) {
        if (strike.m_world) {
          strike.m_event.set_stage(3);
          strike.m_event.mutable_result()->set_reason("本次攻击无法记录，已中止");
          m_events.push_back(std::move(strike.m_event));
        } else {
          interrupt(strike.m_id, "战斗记录暂时不可用，本次接触已中止");
        }
      }
      return;
    }
    const Id instant = UnixMillis();
    const auto before_contacts = m_events.size();
    for (auto& strike : batch)
      if (!strike.m_world && StrikeMove(strike.m_req.op()))
        commitAction(m_jobs.at(strike.m_id), strike);
    prepareParticipants(frame, batch, instant);
    commitInjuries(frame, combat, instant, injuries, batch);
    for (Id id : consumed) {
      auto& job = m_jobs.at(id);
      if (job.m_view.combat_op() != 31) continue;
      FinishCounter(job, m_sceneTime);
      finishAction(job);
    }
    CombatGroup group;
    for (auto& strike : batch) {
      if (!strike.m_world && !StrikeMove(strike.m_req.op()) &&
          !commitSupply(frame, combat, strike)) continue;
      describeStrike(strike, instant, m_space);
      auto& out = strike.m_out;
      if (strike.m_world) {
        if (strike.m_reliable) recordWarning(strike, instant, group);
      } else {
        auto& job = m_jobs.at(strike.m_id);
        clockCombat(job, m_sceneTime);
        projectVitals(out, job, strike.m_origin, m_sceneTime);
        if (strike.m_reliable) {
          out.set_scene_facts(strikeFacts(strike, instant));
          strike.m_slot->publish(m_space, job.m_epoch, job.m_account, strike.m_id,
              strike.m_event.binding(), strike.m_req, out, &group);
        } else {
          RememberCombat(strike.m_id, strike.m_req, out);
        }
      }
      *strike.m_event.mutable_result() = out;
      m_events.push_back(std::move(strike.m_event));
    }
    group.commit();
    // 上挑和另一击同刻成立时，先发布已提交的上挑，再通知下压被打断。
    std::stable_partition(m_events.begin() + before_contacts, m_events.end(),
                          [](const auto& event) { return event.stage() == 2; });
    flushGrowth();
  }
