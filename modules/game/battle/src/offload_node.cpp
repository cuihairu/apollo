#include "apollo/game/battle/offload_node.hpp"

namespace apollo::game::battle::offload {

namespace {

bool send_msg(IOffloadTransport& uplink, apollo::contract::gen::MsgId msg,
              const std::vector<std::uint8_t>& payload) {
    return uplink.send(OffloadEnvelope{msg, payload});
}

} // namespace

InstanceOffloadNode::InstanceOffloadNode(IOffloadTransport& uplink,
                                         std::uint64_t world_seed)
    : uplink_(uplink), world_seed_(world_seed) {}

bool InstanceOffloadNode::on_envelope(const OffloadEnvelope& envelope) {
    if (!is_offload_msg(envelope.msg) || finished_ || abandoned_) {
        return false;
    }
    switch (envelope.msg) {
    case apollo::contract::gen::MsgId::instance_spawn_request: {
        // One process per scene: accept once, reject a second spawn (§1.3 replica process row)
        if (spawned_) {
            return false;
        }
        InstanceSpawnRequest request;
        if (!decode(envelope.payload, request) || request.instance_id == 0) {
            return false;
        }
        instance_id_ = request.instance_id;
        tick_interval_ms_ = request.tick_interval_ms;
        runtime_ = std::make_unique<apollo::game::battle::BattleRuntime>(
            request.instance_id, world_seed_, this);
        spawned_ = true;
        // ack-on-accept (ADR-017): the reply goes out at the acceptance point,
        // with no synchronous ready round-trip — readiness becomes visible via
        // the directory Advertise (during the skeleton phase carried by the
        // host's notify_ready hook)
        InstanceSpawnReply reply;
        reply.instance_id = instance_id_;
        reply.accepted = true;
        return send_msg(uplink_, apollo::contract::gen::MsgId::instance_spawn_reply,
                        encode(reply));
    }
    case apollo::contract::gen::MsgId::battle_input: {
        if (!spawned_) {
            return false;
        }
        BattleInputMsg input;
        if (!decode(envelope.payload, input) ||
            input.instance_id != instance_id_) {
            return false;
        }
        // Inputs are aligned to the instance tick axis: queued to await their
        // tick (tick() consumes inputs due at the tick)
        inbox_.push_back(std::move(input));
        return true;
    }
    default:
        return false; // 920/922/923 belong to the uplink family; not accepted instance-side
    }
}

bool InstanceOffloadNode::ensure_begun() {
    if (begun_) {
        return true;
    }
    // Participants join lazily on first appearance in an input (collected by
    // the enter segment); BattleRuntime rejects duplicate entry
    for (const auto& queued : inbox_) {
        runtime_->enter_player(static_cast<std::uint64_t>(queued.player_id));
    }
    if (runtime_->players().empty() || !runtime_->begin()) {
        return false;
    }
    begun_ = true;
    return true;
}

bool InstanceOffloadNode::tick(std::uint64_t tick) {
    const bool repeated_tick =
        last_tick_ >= 0 && static_cast<std::uint64_t>(last_tick_) >= tick;
    if (!spawned_ || finished_ || abandoned_ || repeated_tick) {
        return false; // tick numbers strictly increase (replay timeline discipline, clock-and-time)
    }
    if (!ensure_begun()) {
        // No participants yet: empty ticks are tolerated (waiting for entry),
        // but the tick number still advances
        last_tick_ = static_cast<std::int64_t>(tick);
        return true;
    }

    // Consume inputs due at the tick; late arrivals after the tick are
    // dropped; opcodes expand = one runtime input per opcode
    std::vector<apollo::game::battle::BattleInput> inputs;
    std::vector<BattleInputMsg> remaining;
    remaining.reserve(inbox_.size());
    for (auto& queued : inbox_) {
        if (queued.tick < static_cast<std::int64_t>(tick)) {
            continue; // dropped as late (error-surface semantics arrive with the
                      // gameplay batch; silent during the skeleton phase)
        }
        if (queued.tick > static_cast<std::int64_t>(tick)) {
            remaining.push_back(std::move(queued));
            continue;
        }
        for (const auto opcode : queued.opcodes) {
            apollo::game::battle::BattleInput in;
            in.tick = static_cast<std::uint32_t>(tick);
            in.player_id = queued.player_id;
            in.opcode = static_cast<std::uint32_t>(opcode);
            inputs.push_back(in);
        }
    }
    inbox_.swap(remaining);

    runtime_->tick(static_cast<std::uint32_t>(tick), inputs);
    last_tick_ = static_cast<std::int64_t>(tick);

    // Emit a projection each tick (volatile-state projection encoding is
    // settled by battle-determinism; empty during the skeleton phase)
    BattleStateSync sync;
    sync.instance_id = instance_id_;
    sync.tick = last_tick_;
    sync.snapshot_seq = ++snapshot_seq_;
    for (const auto pid : runtime_->players()) {
        sync.players.push_back(static_cast<std::int64_t>(pid));
    }
    return send_msg(uplink_, apollo::contract::gen::MsgId::battle_state_sync,
                    encode(sync));
}

bool InstanceOffloadNode::settle() {
    if (!spawned_ || finished_ || abandoned_) {
        return false;
    }
    if (!ensure_begun()) {
        return false; // no participants means no battle (begin semantics same as runtime)
    }
    // Five-stage closeout: the Rewarding stage is captured via on_reward here
    // (player_id in full order, including zero scores)
    runtime_->finish();
    finished_ = true;

    BattleResult result;
    result.instance_id = instance_id_;
    result.tick = last_tick_;
    result.replay_hash = static_cast<std::int64_t>(runtime_->hash_chain());
    result.player_ids = result_player_ids_;
    result.scores = result_scores_;
    return send_msg(uplink_, apollo::contract::gen::MsgId::battle_result,
                    encode(result));
    // Self-retire: finished_ = true; the host reaps the instance entry
    // (teardown = self-retire after settlement, §3)
}

void InstanceOffloadNode::abandon() {
    if (finished_) {
        return;
    }
    abandoned_ = true;
    inbox_.clear();
    runtime_.reset();
}

void InstanceOffloadNode::on_reward(std::uint64_t player_id, std::int64_t score) {
    result_player_ids_.push_back(static_cast<std::int64_t>(player_id));
    result_scores_.push_back(score);
}

} // namespace apollo::game::battle::offload
