// VehicleScene 的动作时序、玩家真实意图及双方回传。由场景分片独占。

  // 完成全部条件检查和可靠额度预留后才撤回前招或扣除起手体力。
  bool beginMove(auto& frame, Job& job, const auto& actor,
                 const wire::MiningRequest& req,
                 wire::MiningReply& out, CombatSpace& combat, SpaceRules& rules) {
    const auto now = m_sceneTime;
    const int op = req.op();
    auto& v = job.m_view;
    auto& c = job.m_combat;
    const int kind = v.hand_kind();
    const float norm = std::hypot(req.hit_x(),req.hit_y());
    const auto refuse = [&](const char* reason) {
      out.set_reason(reason);
      return false;
    };
    const bool light = op == 30 || op == 40;
    const bool area = AreaMove(op);
    const bool airborne = (actor.m_foot.m_flags & 8) != 0;
    const bool pull = op == 43 && req.qty() == 2;
    const bool slide = op == 43 && req.qty() == 1;
    const bool unarmed = kind == 0;
    const bool melee = kind >= 4 && kind <= 6;
    if (seat(v.entity_id()) || v.carrying())
      return refuse("请先下车并放下手提箱");
    if (c.m_buffs.active(CombatBuff::Stagger, now)) return refuse("失衡中，暂时无法行动");
    if (op == 31 && req.qty() != 2) return refuse("请同时按下横击与纵击进行反制");
    if (op == 43 && (req.qty() < 0 || req.qty() > 2))
      return refuse("位移类型无效");
    if (airborne && !light && !pull) return refuse("请落地后再操作");
    if (!pull && op!=44 && op!=45 && (!std::isfinite(norm) || norm<.001f ||
        !std::isfinite(req.aim_pitch()) || std::abs(req.aim_pitch()) > 90))
      return refuse("请重新指向");
    if ((op != 43 || slide || pull) && op!=44 && op!=45 && actor.m_position.m_z<=CITY)
      return refuse("主城禁止交锋");
    if (area && (req.qty() || req.focused() || req.contract_id()))
      return refuse("范围技能参数不正确");
    if ((op == 30 && !unarmed) || (op == 40 && !melee) ||
        (area && kind != 4 && kind != 5) ||
        ((op == 31 || op == 41 || slide || pull) && !unarmed && !melee) ||
        ((op==42 || op==44) && (kind<7 || kind>10)))
      return refuse("手持物不支持此动作");
    if (op == 41 && unarmed && (req.tool_id() || req.slot()))
      return refuse("已切换到徒手");
    if ((area || op==40 || (op==41 && melee) || op==42 || op==44) &&
        (!c.m_equipped || c.m_equipped!=req.tool_id() || job.m_slot!=req.slot()))
      return refuse("装备已变，请按当前装备重试");
    const bool switch_guard = op == 31 || (op == 43 && req.qty() == 0);
    const bool cancel_windup = switch_guard && v.attacking() &&
        req.parent_id() == job.m_request && canWithdraw(job);
    const bool cancel_recovery = op == 43 && req.qty() == 0 && !v.attacking() &&
        (v.combat_op() == 30 || v.combat_op() == 40 || v.combat_op() == 41);
    const unsigned supply = op == 44 ? AMMO : op == 45 ? MEDICINE : 0;
    if (supply & (job.m_pendingSupply | job.m_refreshSupplies))
      return refuse("该补给数量正在核对");
    if ((job.m_request && !cancel_windup) || job.m_refreshLoadout ||
        ChangesLoadout(job.m_pendingOp) ||
        req.request_id()==job.m_cancelled ||
        (now < job.m_nextStrike && !cancel_recovery && !cancel_windup))
      return refuse("请等待当前动作收势");
    if (op == 31 && now < c.m_nextCounter) return refuse("反制尚未恢复");
    if (slide && now - c.m_lastSprint > Milliseconds(200))
      return refuse("请在疾跑中滑步");
    if (airborne && light && c.m_airStrikes >= 2)
      return refuse("空中连击结束，请落地");
    if (op==42 && c.m_loaded<=0) return refuse("当前装备已空，按 R 补充");
    if (op==44 && (c.m_spare<=0 || c.m_loaded>=c.m_capacity))
      return refuse(c.m_spare<=0 ? "没有备用补给" : "当前装备已满");
    if (op==45 && (c.m_medicine<=0 || v.hp()>=100))
      return refuse(v.hp()>=100 ? "生命已满" : "没有恢复品");
    const bool follow = light && c.m_previousKind == kind &&
        c.m_previousCombo == 1 && now <= c.m_lastLight + Milliseconds(700);
    const int combo = op == 43 ? req.qty() : follow ? 2 : 1;
    const bool focused = (light || op == 41 || op == 42) && req.focused();
    // 分支由权威装备、连击状态与防具决定。客户端不能指定动作模板、伤害或消耗。
    const int family = op == 43 ? req.qty() :
        ((op >= 40 && op <= 42) || area) ? kind : 0;
    auto geometry = MoveGeometry(op, family, focused);
    if (!geometry) return refuse("当前装备没有对应动作");
    const auto prepare = [&](int variant) {
      const Id key = (op * 100 + family) * 10 + variant;
      return combat.prepareContact(rules, actor.m_binding, req.request_id(), v.life_id(),
          key, v.hp(), static_cast<int>(c.m_attributes.m_stamina), req.hit_x(), req.hit_y());
    };
    auto cast = prepare(follow ? 1 :
        (op == 43 && !slide && !pull && c.m_attributes.m_armorKind == 12 ? 3 : 0));
    if (!cast) return refuse("体力不足或技能不可用");
    auto spec = *geometry;
    spec.m_cost = cast->m_effect.m_cost;
    spec.m_damage = -cast->m_effect.m_healthDelta;
    spec.m_range = cast->m_rule.m_radiusMeters;
    spec.m_impact = static_cast<int>(cast->delay().count());
    spec.m_duration = static_cast<int>(cast->recovery().count());
    std::optional<ContactSkill> second;
    if (spec.m_second) {
      second = prepare(2);
      if (!second || second->delay() <= cast->delay() || second->delay() >= cast->recovery())
        return refuse("技能后续段不可用");
      spec.m_second = static_cast<int>(second->delay().count());
      spec.m_secondDamage = -second->m_effect.m_healthDelta;
      spec.m_secondRange = second->m_rule.m_radiusMeters;
    }
    const int cost = spec.m_cost;
    float dir_x = 0, dir_z = 0, pitch = 0;
    if (pull) {
      const auto anchor = m_sites.find("anchor" + std::to_string(req.site_id()));
      if (anchor == m_sites.end()) return refuse("未找到牵引点");
      const auto from = actor.m_position;
      auto to = anchor->second;
      to.m_y = ground(to.m_z) + 3.6f;
      const float distance = std::hypot(to.m_x - from.m_x, to.m_z - from.m_z);
      if (distance < 2.f || distance > spec.m_range)
        return refuse("牵引点不在范围内");
      if (!clearsScene({from.m_x, from.m_y + 1.f, from.m_z}, to))
        return refuse("牵引路径有遮挡");
      c.m_pullStart = from;
      c.m_pullEnd = to;
      dir_x = (to.m_x - from.m_x) / distance;
      dir_z = (to.m_z - from.m_z) / distance;
      pitch = std::atan2(to.m_y - from.m_y, distance) / yard::DEG;
    } else if (op == 44 || op == 45) {
      dir_x = std::sin(actor.m_motion.m_view * yard::DEG);
      dir_z = std::cos(actor.m_motion.m_view * yard::DEG);
    } else {
      dir_x = req.hit_x() / norm;
      dir_z = req.hit_y() / norm;
    }
    SwordTravel motion;
    motion.begin(kind, op, focused, combo, airborne);
    if (area && !motion.m_curve)
      return refuse("当前场景缺少技能位移");
    std::vector<CombatSlot> slots;
    if (TimedCombat(op)) {
      const int count = second ? 2 : 1;
      for (int i = 0; i < count; ++i) {
        slots.emplace_back(false);
        if (!slots.back() || !slots.back().healthy())
          return refuse("战斗记录空间不足，本次未起手");
      }
    }
    if (cancel_windup || cancel_recovery) sampleMotion(frame, actor, job);
    if (cancel_windup)
      interrupt(v.entity_id(), "前招已撤回，改为防守");
    else if (job.m_intent.request_id())
      finishAction(job);
    job.m_slots = std::move(slots);
    job.m_acceptOrder = ++m_acceptOrder;
    job.m_intent = req;
    c.m_sword = motion;
    c.m_skill.begin(*cast, second, now);
    job.m_firstDue = c.m_skill.due();
    job.m_firstContact = false;
    c.m_move = spec;
    if (area) {
      c.m_areaStart = actor.m_position;
      c.spend(cost, now);
    }
    c.m_begin = job.m_started = now;
    c.beginProtection(op, combo, {v.entity_id(), req.request_id()});
    c.m_spent = false;
    if (airborne && light) ++c.m_airStrikes;
    if (!light) c.m_previousCombo = 0;
    c.m_originYaw = std::atan2(dir_x, dir_z) / yard::DEG;
    c.m_viewYaw = actor.m_motion.m_view;
    c.m_forwardSteps = 0;
    job.m_swingDuration = c.m_move.m_impact;
    job.m_nextStrike = now + Milliseconds(c.m_move.m_duration);
    v.set_elapsed_ms(0);
    v.set_duration_ms(c.m_move.m_duration);
    v.set_impact_ms(c.m_move.m_impact);
    v.set_guarding(false);
    v.set_attacking(TimedCombat(op));
    v.set_combat_id(req.request_id());
    v.set_combat_op(op);
    v.set_dir_x(dir_x);
    v.set_dir_z(dir_z);
    v.set_combo(combo);
    v.set_focused(focused);
    v.set_aim_pitch(op == 42 ? req.aim_pitch() : pitch);
    if (op == 31) {
      c.m_nextCounter = job.m_nextStrike;
    } else if (op==43) {
      c.m_forwardSteps = c.motionSteps();
      c.spend(cost,now);
    } else {
      job.m_request = req.request_id();
    }
    return true;
  }

  // 战斗现场时间全用本机同一单调时钟，日志与平台另用 Unix 毫秒。
  static int64_t SceneMillis(TimePoint time) {
    return std::chrono::duration_cast<Milliseconds>(time.time_since_epoch()).count();
  }

  // 一次起手的固定段使用独立原单。下压不会覆盖上挑已产生的结论。
  static wire::MiningRequest SegmentIntent(const Job& job) {
    auto req = job.m_intent;
    if (job.m_combat.m_skill.following()) {
      req.set_contract_id(req.request_id());
      req.set_request_id(req.request_id() ^ Id{1});
    }
    return req;
  }

  // 需玩家选择释放的动作，其他攻击完全由配置驱动。
  static bool Held(const Job& job) {
    return job.m_intent.op() == 41 ||
           (job.m_intent.op() == 42 && job.m_view.hand_kind() == 9);
  }

  // 接触与运动采样共用同一个有效时刻，单独扣蓄势体力不构成接触。
  bool contactDue(const Job& job) const {
    return job.m_view.attacking() && job.m_combat.m_skill.due() <= m_sceneTime &&
           (!Held(job) || job.m_release.request_id());
  }

  // 中止或切换本人动作前，先应用上次已采样时点至当前毫秒的真实位移。
  void sampleMotion(auto& frame, const auto& actor, Job& job) {
    if (!job.m_combat.m_sword.m_curve) return;
    auto moved = actor;
    swordMotion(moved, frame.m_actors, job, m_sceneTime, frame.grid());
    if (moved.m_position == actor.m_position) return;
    frame.place(moved);
    job.m_lastPosition = moved.m_position;
  }

  // 自动段在到点即封闭。真实松手最迟只允许到承诺时限之前。
  bool canWithdraw(const Job& job) const {
    const auto& c = job.m_combat;
    return job.m_view.attacking() &&
           m_sceneTime < c.m_begin + Milliseconds(c.m_move.m_commit) &&
           (!job.m_release.request_id() || m_sceneTime < c.m_skill.due());
  }

  // 各角色仅贡献下一个内部时点。已松手的最早释放点可能早于登记时刻。
  TimePoint nextActionTime(const Job& job) const {
    auto time = TimePoint::max();
    if (job.m_buffer.request_id())
      time = std::min(job.m_expires, job.m_nextStrike);
    if (!job.m_intent.request_id()) return time;
    if (!job.m_view.attacking()) return std::min(time, job.m_nextStrike);
    const auto& c = job.m_combat;
    if (!Held(job)) return std::min(time, c.m_skill.due());
    time = std::min(time, c.m_begin + Milliseconds(c.m_move.m_commit));
    if ((job.m_intent.op() == 41 && !c.m_spent) || job.m_release.request_id())
      time = std::min(time, std::max(c.m_skill.due(), m_sceneTime));
    return time;
  }

  // 本人原单及真实状态只留在发起者的消息中。
  wire::CombatEvent playerEvent(const Job& job, const wire::MiningRequest& req,
                                int stage, const wire::MiningReply& reply) const {
    const auto& v = job.m_view;
    const auto& c = job.m_combat;
    wire::CombatEvent event;
    event.set_actor_id(v.entity_id());
    event.set_life_id(req.life_id());
    event.set_root_id(req.contract_id() ? req.contract_id() : req.request_id());
    event.set_intent_seq(req.intent_seq());
    event.set_related_input(req.movement_seq());
    event.set_binding(job.m_intentSession);
    event.set_space_id(m_space);
    event.set_owner_epoch(job.m_epoch);
    event.set_op(req.op());
    event.set_stage(stage);
    event.set_segment(req.contract_id() ? 2 : 1);
    event.set_start_ms(SceneMillis(stage == 4 ? m_sceneTime : c.m_begin));
    event.set_due_ms(SceneMillis(m_sceneTime));
    event.set_actual_ms(SceneMillis(Clock::now()));
    event.set_movement_tick(m_sceneTick);
    event.set_movement_seq(job.m_lastMovement);
    event.set_x(job.m_lastPosition.m_x);
    event.set_z(job.m_lastPosition.m_z);
    event.set_dir_x(v.dir_x());
    event.set_dir_z(v.dir_z());
    event.set_combo(v.combo());
    event.set_hand_kind(v.hand_kind());
    event.set_focused(v.focused());
    event.set_end_ms(SceneMillis(job.m_nextStrike));
    if (stage == 1) {
      event.set_next_ms(SceneMillis(c.m_skill.due()));
      if (c.m_move.m_second)
        event.set_second_ms(SceneMillis(c.m_begin + Milliseconds(c.m_move.m_second)));
    }
    *event.mutable_result() = reply;
    return event;
  }

  // 只附带此事件已公开的玩家。逐击分配后的中间血量仍在 hits 内，
  // 同刻所有出手、死亡、打断和接招合并后的绝对状态来自本批最终读帧。
  static void AppendFinalPose(const auto& frame, wire::CombatEvent& event,
                              Id entity, Id life) {
    const auto it = frame.m_actors.find(entity);
    if (it == frame.m_actors.end() || !life || it->second.m_lifeId != life)
      return;
    const auto& actor = it->second;
    const auto& foot = actor.m_foot;
    auto* pose = event.add_final_poses();
    pose->set_entity_id(entity);
    pose->set_entity_generation(actor.m_binding.m_generation);
    pose->set_life_id(life);
    pose->set_x(actor.m_position.m_x);
    pose->set_y(actor.m_position.m_y);
    pose->set_z(actor.m_position.m_z);
    pose->set_yaw(foot.m_yaw);
    pose->set_pitch(foot.m_pitch);
    pose->set_flags(foot.m_flags);
    pose->set_control(foot.m_control);
    pose->set_seat(foot.m_seat);
    pose->set_hp(actor.m_health);
    pose->set_dead(actor.m_dead);
    pose->set_stagger_until_ms(actor.m_staggerUntilMs);
    pose->set_action_id(actor.m_actionId);
  }

  // 先发布给本人，再投影给受影响的角色和附近观察者。内部事实不出场景。
  void dispatchEvents(auto& frame, PublicationStamp publication,
                      SceneTrace* trace) {
    // 仅为有私人耗体的目标保留命中下标。同一目标的多项耗体逐项还原。
    std::vector<std::pair<Id, int>> pressure;
    std::vector<std::pair<Id, Id>> targets;
    for (auto& event : m_events) {
      event.set_space_id(m_space);
      event.set_commit_seq(++m_commitSeq);
      event.set_owner_epoch(publication.m_ownerEpoch);
      auto* stamp = event.mutable_publication();
      stamp->set_owner_epoch(publication.m_ownerEpoch);
      stamp->set_revision(publication.m_stateVersion);
      stamp->set_logical_ms(publication.m_logicalMs);
      auto* reply = event.mutable_result();
      reply->clear_scene_facts();
      // 多个命中项可指向同一生命。只发送一次批末值，不改变逐击次序。
      AppendFinalPose(frame, event, event.actor_id(), event.life_id());
      targets.clear();
      for (const auto& hit : reply->hits()) {
        if (hit.victim_id() != event.actor_id() || hit.victim_life() != event.life_id())
          targets.emplace_back(hit.victim_id(), hit.victim_life());
      }
      if (targets.size() > 1) {
        std::ranges::sort(targets);
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
      }
      for (const auto& [id, life] : targets) AppendFinalPose(frame, event, id, life);

      std::vector<Id> audience;
      auto source = frame.m_actors.find(event.actor_id());
      const bool deliver_owner = source != frame.m_actors.end() &&
          source->second.m_binding.m_sessionEpoch == event.binding();
      if (deliver_owner || trace) {
        auto original = std::make_shared<const wire::CombatEvent>(event);
        if (trace) trace->m_events.push_back(original);
        if (deliver_owner)
          frame.combatEvent(event.actor_id(), std::move(original));
      }
      if (source != frame.m_actors.end()) {
        if (event.stage() == 4 ||
            (event.stage() == 3 && !event.start_ms())) continue;
        audience = frame.visibleActors(source->second.m_binding);
        std::erase(audience, event.actor_id());
      } else if (event.op() < 0) {
        auto nearby = frame.grid().nearby({event.x(), 4.6f, event.z()},
                                          frame.viewRadius(), 2 * frame.m_actors.size());
        if (nearby) audience = std::move(*nearby);
      }
      wire::MiningReply visible;
      visible.set_op(event.op());
      visible.set_ok(reply->ok());
      visible.set_reason(reply->reason());
      visible.set_hit_result(reply->hit_result());
      pressure.clear();
      for (int i = 0; i < reply->hits_size(); ++i) {
        const auto& hit = reply->hits(i);
        if (frame.m_actors.contains(hit.victim_id()))
          audience.push_back(hit.victim_id());
        if (hit.pressure()) pressure.emplace_back(hit.victim_id(), i);
        auto* seen = visible.add_hits();
        *seen = hit;
        seen->clear_pressure();
      }
      if (event.source_id()) audience.push_back(event.source_id());
      if (audience.empty()) continue;
      // 可见者、直接受击者和中断来源可能重叠。按原实体顺序只投递一次。
      if (!std::ranges::is_sorted(audience)) std::ranges::sort(audience);
      audience.erase(std::unique(audience.begin(), audience.end()), audience.end());
      std::ranges::sort(pressure);
      event.clear_binding();
      event.clear_stamina_before();
      event.clear_related_input();
      event.clear_intent_seq();
      event.clear_movement_seq();
      reply->Swap(&visible);
      // 此时 event 只含公开字段，visible 持有原始回执。普通旁观者共享一份。
      std::shared_ptr<const wire::CombatEvent> common;
      std::size_t common_bytes = 0;
      auto next = pressure.begin();
      for (Id id : audience) {
        if (!combatReady(id)) continue;
        while (next != pressure.end() && next->first < id) ++next;
        if (next != pressure.end() && next->first == id) {
          auto personal = std::make_shared<wire::CombatEvent>(event);
          do {
            const int i = next->second;
            personal->mutable_result()->mutable_hits(i)->set_pressure(
                visible.hits(i).pressure());
            ++next;
          } while (next != pressure.end() && next->first == id);
          frame.combatEvent(id, std::move(personal));
        } else {
          if (!common) {
            common = std::make_shared<const wire::CombatEvent>(event);
            common_bytes = common->ByteSizeLong();
          }
          frame.combatEvent(id, common, common_bytes);
        }
      }
    }
    m_events.clear();
  }

  // 操作结束只释放剩余预约，不抹掉已经扣除的体力、冷却或已提交的段。
  static void closeAction(Job& job) {
    job.m_slots.clear();
    job.m_intent.Clear();
    job.m_release.Clear();
    job.m_combat.m_skill.cancel();
    job.m_combat.clearProtection();
  }

  // 已结算末段在收势结束或合法切换时关闭展示，不改写各段结果。
  void finishAction(Job& job) {
    if (!job.m_intent.request_id()) return;
    wire::MiningReply result;
    result.set_ok(1);
    result.set_op(job.m_intent.op());
    result.set_request_id(job.m_intent.request_id());
    result.set_stamina(static_cast<int>(job.m_combat.m_attributes.m_stamina));
    auto event = playerEvent(job, SegmentIntent(job), 6, result);
    event.set_end_ms(SceneMillis(m_sceneTime));
    m_events.push_back(std::move(event));
    job.m_view.clear_combat_op();
    job.m_view.clear_focused();
    job.m_combat.m_sword = {};
    job.m_combat.m_forwardSteps = 0;
    closeAction(job);
  }

  // 缓存或已开始的原动作都产生可查明的终止原因。
  void reportAbort(Job& job, const wire::MiningRequest& req,
                   const char* reason, Id source, bool buffered) {
    const Id id = job.m_view.entity_id();
    wire::MiningReply out, prior;
    out.set_request_id(req.request_id());
    out.set_parent_id(req.parent_id());
    out.set_intent_seq(req.intent_seq());
    out.set_op(req.op());
    out.set_space_id(m_space);
    out.set_reason(reason);
    out.set_life_id(req.life_id());
    out.set_stamina(static_cast<int>(job.m_combat.m_attributes.m_stamina));
    out.set_stagger_ms(Remaining(job.m_combat.staggerEnd(), m_sceneTime));
    if (!QueryCombat(id, req.request_id(), prior) || prior.ok() == 2 || prior.ok() == 3)
      RememberCombat(id, req, out);
    auto event = playerEvent(job, req, 3, out);
    if (buffered) event.set_start_ms(0);
    event.set_source_id(source);
    event.set_end_ms(SceneMillis(std::max(m_sceneTime, job.m_combat.staggerEnd())));
    m_events.push_back(std::move(event));
  }

  // 主动撤回、中断和角色控制权改变都只关闭未生效的当前段。
  void abortCurrent(Job& job, const char* reason, Id source) {
    reportAbort(job, SegmentIntent(job), reason, source, false);
  }

  // 被替换的预输入有独立终态，重发原号不能重新排队。
  void abandonBuffered(Job& job, const char* reason, Id source = 0) {
    if (!job.m_buffer.request_id()) return;
    reportAbort(job, job.m_buffer, reason, source, true);
    job.m_buffer.Clear();
    job.m_bufferRelease.Clear();
  }

  // 受理前先处理已经生效的消耗和到期状态，避免边界上先撤回再扣体。
  void updateAction(auto& frame, const auto& actor, Job& job, bool allow) {
    job.m_lastPosition = actor.m_position;
    job.m_lastMovement = actor.m_inputSeq;
    if (job.m_buffer.request_id() && m_sceneTime >= job.m_expires)
      abandonBuffered(job, "预输入已超过 300 毫秒，请重新操作");
    if (!job.m_intent.request_id()) return;
    const auto& c = job.m_combat;
    const auto id = job.m_view.entity_id();
    if (!job.m_view.attacking()) {
      if (m_sceneTime >= job.m_nextStrike) {
        sampleMotion(frame, actor, job);
        finishAction(job);
      }
      return;
    }
    if (job.m_intent.op() == 41) job.m_combat.payCharge(m_sceneTime);
    if (!allow || job.m_slots.empty() || !job.m_slots.back().healthy()) {
      interrupt(id, "战斗结果暂不可记录，本次剩余动作已停止");
      return;
    }
    if (actor.m_foot.m_control || seat(id) || job.m_view.dead() ||
        !c.m_skill.matches(actor.m_binding, job.m_view.life_id(), job.m_request) ||
        (actor.m_position.m_z <= CITY && job.m_intent.op() < 44) ||
        (AreaMove(job.m_intent.op()) &&
         ((actor.m_foot.m_flags & 8) || actor.m_position.m_z <= CITY))) {
      interrupt(id, "位置、控制权或生命已变化，本次动作已停止");
      return;
    }
    if (Held(job) && m_sceneTime >= c.m_begin + Milliseconds(c.m_move.m_commit))
      interrupt(id, "超过本次蓄势释放时限，请重新起手");
  }

  // 起手时才预留、扣体和冻结表内分支，往返延时不改变下次生效时点。
  bool startIntent(auto& frame, Job& job, const auto& actor,
                   const wire::MiningRequest& req,
                   wire::MiningReply& out, CombatSpace& combat, SpaceRules& rules) {
    const auto before = job.m_combat.m_attributes.m_stamina;
    if (!beginMove(frame, job, actor, req, out, combat, rules)) return false;
    out.set_ok(TimedCombat(req.op()) ? 2 : 1);
    projectVitals(out, job, actor.m_position, m_sceneTime);
    RememberCombat(job.m_view.entity_id(), req, out);
    auto event = playerEvent(job, req, 1, out);
    event.set_stamina_before(static_cast<int>(before));
    m_events.push_back(std::move(event));
    return true;
  }

  // 同刻接触和新防守完成后，未被打断的下一击才有开始资格。
  void startBuffered(auto& frame, Job& job, CombatSpace& combat,
                     SpaceRules& rules, bool allow) {
    if (!job.m_buffer.request_id()) return;
    if (!allow || job.m_view.dead() || m_sceneTime >= job.m_expires) {
      abandonBuffered(job, "已失去接招资格，请重新操作");
      return;
    }
    if (job.m_nextStrike > m_sceneTime) return;
    const auto id = job.m_view.entity_id();
    const auto& actor = frame.m_actors.at(id);
    auto req = std::exchange(job.m_buffer, {});
    auto release = std::exchange(job.m_bufferRelease, {});
    wire::MiningReply out;
    out.set_request_id(req.request_id());
    out.set_parent_id(req.parent_id());
    out.set_intent_seq(req.intent_seq());
    out.set_space_id(m_space);
    out.set_op(req.op());
    if (actor.m_foot.m_control || actor.m_binding.m_sessionEpoch != job.m_intentSession ||
        job.m_view.life_id() != req.life_id() ||
        !startIntent(frame, job, actor, req, out, combat, rules)) {
      reportAbort(job, req, out.reason().empty() ? "已失去接招资格" :
                        out.reason().c_str(), 0, true);
      return;
    }
    job.m_release = std::move(release);
  }

  // 单次调用只确认本次意图。后续接触、打断与结束由场景主动发布。
  std::string skillIntent(auto& frame, const auto& actor, Job& job,
                          const wire::MiningRequest& req,
                          CombatSpace& combat, SpaceRules& rules) {
    const Id id = actor.m_binding.m_entity;
    wire::MiningReply out;
    if (RecallCombat(id, req, out)) return out.SerializeAsString();
    out.set_request_id(req.request_id());
    out.set_parent_id(req.parent_id());
    out.set_intent_seq(req.intent_seq());
    out.set_space_id(m_space);
    out.set_op(req.op());
    const auto complete = [&](int ok, const char* why) {
      out.set_ok(ok);
      if (why) out.set_reason(why);
      if (!ok) out.set_reject_at("VehicleScene");
      projectVitals(out, job, actor.m_position, m_sceneTime);
      if (ok != 2 && ok != 3) RememberCombat(id, req, out);
      return out.SerializeAsString();
    };
    const auto conflict = [&](const wire::MiningRequest& original, int ok) {
      if (original.SerializeAsString() == req.SerializeAsString())
        return complete(ok, nullptr);
      out.set_reason("原号参数不一致，请核对原动作");
      out.set_reject_at("VehicleScene");
      return out.SerializeAsString();
    };
    if (req.request_id() && job.m_intent.request_id() == req.request_id())
      return conflict(job.m_intent, 2);
    if (req.request_id() && job.m_buffer.request_id() == req.request_id())
      return conflict(job.m_buffer, 3);
    if (req.finish() || req.intent_kind() < 1 || req.intent_kind() > 3 ||
        !req.intent_seq() || req.request_id() <= 1 || !(req.request_id() & 1))
      return complete(0, "战斗意图或请求号无效");
    if (job.m_intentSession != actor.m_binding.m_sessionEpoch) {
      job.m_intentSession = actor.m_binding.m_sessionEpoch;
      job.m_highIntent = 0;
    }
    if (req.intent_seq() <= job.m_highIntent)
      return complete(0, "本绑定已有更新的战斗意图，请查询原动作");
    job.m_highIntent = req.intent_seq();
    if (!req.life_id() || req.life_id() != job.m_view.life_id() || job.m_view.dead())
      return complete(0, "本次生命已变化，请等待同步");
    updateAction(frame, actor, job, true);
    const auto op = req.op();
    const auto parent = req.parent_id();
    const bool buffered = parent && parent == job.m_buffer.request_id() &&
                          op == job.m_buffer.op();
    const bool current = parent && parent == job.m_intent.request_id() &&
                         op == job.m_intent.op();
    if (req.intent_kind() == 3) {
      if (buffered) {
        abandonBuffered(job, "已撤回下一击");
        return complete(1, "已撤回下一击");
      }
      if (!current) return complete(0, "指定动作已结束或尚未建立");
      if (!canWithdraw(job))
        return complete(0, "已到动作确定点，原动作继续");
      sampleMotion(frame, actor, job);
      interrupt(id, "本人已撤回动作");
      return complete(1, "动作已撤回");
    }
    if (req.intent_kind() == 2) {
      if (buffered && op == 41 && !job.m_bufferRelease.request_id()) {
        job.m_bufferRelease = req;
        return complete(1, "接招时按最早释放点处理");
      }
      if (!current) return complete(0, "指定动作已结束或尚未建立");
      if (op == 31) {
        job.m_view.set_guarding(false);
        return complete(1, nullptr);
      }
      if (!job.m_view.attacking() || !Held(job) || job.m_release.request_id())
        return complete(0, "当前动作无需再次松手");
      if (op == 42) {
        const float norm = std::hypot(req.hit_x(), req.hit_y());
        if (!std::isfinite(norm) || norm < .001f || !std::isfinite(req.aim_pitch()) ||
            std::abs(req.aim_pitch()) > 90)
          return complete(0, "未取得有效释放方向");
      }
      job.m_release = req;
      return complete(1, "已登记松手");
    }
    if (op == 31 && !req.qty()) {
      job.m_view.set_guarding(false);
      return complete(1, nullptr);
    }
    const bool defense = op == 31 || (op == 43 && req.qty() == 0);
    if (parent && parent != job.m_intent.request_id() &&
        (job.m_view.combat_id() != parent || job.m_view.attacking()))
      return complete(0, "指定的前招已经变化");
    if (defense)
      abandonBuffered(job, "已选择防守，取消尚未发动的下一击");
    const bool chain = op == 30 || op == 40 || op == 41;
    if (chain && m_sceneTime < job.m_nextStrike && job.m_intent.request_id() &&
        !job.m_view.dead() && (job.m_intent.op() == 30 || job.m_intent.op() == 40 ||
        (job.m_intent.op() == 41 && !job.m_view.attacking()) ||
        AreaMove(job.m_intent.op()))) {
      const auto deadline = m_sceneTime + Milliseconds(300);
      if (job.m_nextStrike >= deadline)
        return complete(0, "距下一次可起手仍有至少 300 毫秒，本次没有缓存");
      abandonBuffered(job, "已由新输入替换");
      job.m_buffer = req;
      job.m_expires = deadline;
      auto answer = complete(3, "已缓存，未扣体力");
      RememberCombat(id, req, out);
      m_events.push_back(playerEvent(job, req, 4, out));
      return answer;
    }
    if (!startIntent(frame, job, actor, req, out, combat, rules)) return complete(0, nullptr);
    if (job.m_buffer.request_id()) abandonBuffered(job, "已由新动作替换");
    return out.SerializeAsString();
  }

