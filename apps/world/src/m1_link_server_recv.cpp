// m1_link_server split unit (LAY-008): raw-frame admission face - 12 handle_*_frame contracts
// decode + host callback delivery (944/952/956/960/963/967 upstream commands and 945/953/957/929
// cell return path, 939 client_deliver return path, 932 envelope-frame admission incl. raw envelope forward seam).
#include "m1_link_server_impl.hpp"

#if !defined(_WIN32)

namespace world_app {

void M1LinkServerImpl::handle_cell_client_deliver_frame(const std::uint8_t* data,
                                      std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::client_deliver), data, size,
                              fields)
        || fields.size() != 3) {
        ++rejected_;
        return;
    }
    sendClientDeliver(
        static_cast<std::uint64_t>(fields[0].integer),
        static_cast<std::uint32_t>(fields[1].integer),
        std::move(fields[2].bytes));
}

void M1LinkServerImpl::handle_debug_eval_frame(const std::string& peer, const std::uint8_t* data,
                             std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::debug_eval_request), data, size, fields)
        || fields.size() != 3 || on_debug_eval_ == nullptr) {
        ++rejected_;
        return;
    }
    DebugEvalRequest req;
    req.eval_id = static_cast<std::uint64_t>(fields[0].integer);
    req.scene_id = static_cast<std::uint64_t>(fields[1].integer);
    req.source = fields[2].text;
    on_debug_eval_(peer, req);
}

void M1LinkServerImpl::handle_module_rollout_frame(const std::string& peer, const std::uint8_t* data,
                                 std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::module_rollout_request), data, size,
                              fields)
        || fields.size() != 8 || on_module_rollout_ == nullptr) {
        ++rejected_;
        return;
    }
    ModuleRolloutRequest req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.op = static_cast<std::int32_t>(fields[1].integer);
    req.name = fields[2].text;
    req.version = static_cast<std::uint64_t>(fields[3].integer);
    req.deps = fields[4].text;
    req.source = fields[5].text;
    req.observe_ticks = static_cast<std::uint64_t>(fields[6].integer);
    req.fault_threshold = static_cast<std::uint64_t>(fields[7].integer);
    on_module_rollout_(peer, req);
}

void M1LinkServerImpl::handle_world_drain_frame(const std::string& peer, const std::uint8_t* data,
                              std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::world_drain_request), data, size, fields)
        || fields.size() != 3 || on_world_drain_ == nullptr) {
        ++rejected_;
        return;
    }
    WorldDrainRequest req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.op = static_cast<std::int32_t>(fields[1].integer);
    req.deadline_s = fields[2].integer;
    on_world_drain_(peer, req);
}

void M1LinkServerImpl::handle_cell_register_frame(const std::string& peer, const std::uint8_t* data,
                                std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (on_cell_register_ == nullptr) {
        ++rejected_;
        return;
    }
    // 960 wire format backward compatibility (L109 auth-credential close out): new frames carry
    // 11 fields (the 11th = credential). When an old cell registers with the 10-field legacy
    // format (no credential), the decode layer strips by the old field count: the credential is
    // treated as unproven (empty), and the admission face adjudicates per registerToken config
    // (nonempty config = reject with code 6). Thus legacy frames are admitted only with auth off
    // (empty registerToken); with auth on, they are rejected at credential adjudication with code 6
    // and never reach the compat-whitelist path (world_app.cpp checks credentials first).
    // During mixed rollout with auth off, only legacy cells that explicitly declare a whitelist
    // projection pass the compat gate (see config.hpp compatWhitelist); they are not silently
    // discarded merely for using the old format.
    const bool full = wire::decode_payload(
        id_of(MsgId::cell_register_request), data, size, fields);
    const bool ok = full ? true
                         : wire::decode_payload_fields(
                               id_of(MsgId::cell_register_request), data, size,
                               fields, 10);
    if (!ok) {
        ++rejected_;
        return;
    }
    CellRegisterRequest req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.cell_id = static_cast<std::uint64_t>(fields[1].integer);
    req.start_epoch = static_cast<std::uint64_t>(fields[2].integer);
    req.host = fields[3].text;
    req.port = static_cast<std::int32_t>(fields[4].integer);
    req.capabilities = static_cast<std::int32_t>(fields[5].integer);
    req.compat = fields[6].integer;
    req.load = static_cast<std::int32_t>(fields[7].integer);
    req.drain_state = static_cast<std::int32_t>(fields[8].integer);
    req.ready = fields[9].integer != 0;
    req.credential = full ? fields[10].text : std::string{};
    on_cell_register_(peer, req);
}

void M1LinkServerImpl::handle_cell_retire_frame(const std::string& peer, const std::uint8_t* data,
                              std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::cell_retire_request), data, size, fields)
        || fields.size() != 3 || on_cell_retire_ == nullptr) {
        ++rejected_;
        return;
    }
    CellRetireRequest req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.op = static_cast<std::int32_t>(fields[1].integer);
    req.cell_id = static_cast<std::uint64_t>(fields[2].integer);
    on_cell_retire_(peer, req);
}

void M1LinkServerImpl::handle_cell_space_report_frame(const std::string& peer, const std::uint8_t* data,
                                    std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::cell_space_report), data, size, fields)
        || fields.size() != 6 || on_cell_space_report_ == nullptr) {
        ++rejected_;
        return;
    }
    CellSpaceReport req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.cell_id = static_cast<std::uint64_t>(fields[1].integer);
    req.start_epoch = static_cast<std::uint64_t>(fields[2].integer);
    req.space_id = static_cast<std::uint64_t>(fields[3].integer);
    req.applied_version = static_cast<std::uint64_t>(fields[4].integer);
    req.applied_mgmt_epoch = static_cast<std::uint64_t>(fields[5].integer);
    on_cell_space_report_(peer, req);
}

void M1LinkServerImpl::handle_cell_space_reclaim_done_frame(
    const std::string& peer, const std::uint8_t* data, std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::cell_space_reclaim_done), data, size, fields)
        || fields.size() != 4 || on_cell_space_reclaim_done_ == nullptr) {
        ++rejected_;
        return;
    }
    CellSpaceReclaimDone done;
    done.request_id = static_cast<std::uint64_t>(fields[0].integer);
    done.cell_id = static_cast<std::uint64_t>(fields[1].integer);
    done.start_epoch = static_cast<std::uint64_t>(fields[2].integer);
    done.space_id = static_cast<std::uint64_t>(fields[3].integer);
    on_cell_space_reclaim_done_(peer, done);
}

void M1LinkServerImpl::handle_space_create_frame(const std::string& peer,
                                                 const std::uint8_t* data,
                                                 std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::space_create_request), data, size, fields)
        || fields.size() != 2 || on_space_create_ == nullptr) {
        ++rejected_;
        return;
    }
    SpaceCreateRequest req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.cell_id = static_cast<std::uint64_t>(fields[1].integer);
    on_space_create_(peer, req);
}

void M1LinkServerImpl::handle_squad_capacity_request_frame(
    const std::string& peer, const std::uint8_t* data, std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::squad_capacity_request), data, size, fields)
        || fields.size() != 6 || on_squad_capacity_request_ == nullptr) {
        ++rejected_;
        return;
    }
    SquadCapacityRequest req;
    req.request_id = static_cast<std::uint64_t>(fields[0].integer);
    req.party_id = static_cast<std::uint64_t>(fields[1].integer);
    req.instance_id = static_cast<std::uint64_t>(fields[2].integer);
    req.cell_id = static_cast<std::uint64_t>(fields[3].integer);
    req.roster_hash = fields[4].text;
    req.slots = static_cast<std::int32_t>(fields[5].integer);
    on_squad_capacity_request_(peer, req);
}

bool M1LinkServerImpl::relay_squad_frame(const std::string& peer, std::uint16_t msg_id,
                                         const std::vector<wire::FieldValue>& fields) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr) {
        return false;
    }
    auto* target = mgr->link(peer);
    if (target == nullptr || target->state() != link::LinkState::kUp) {
        return false;
    }
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(msg_id, fields, payload)) {
        return false;
    }
    // Dumb relay discipline (same as the Base pipe): kAccepted = handed to the
    // link; every other outcome is a counted drop with no retry (retry semantics
    // belong to a later batch).
    return target->send(msg_id, payload.data(), payload.size(),
                        link::SendClass::kReliable) == link::SendCode::kAccepted;
}

void M1LinkServerImpl::sweep_squad_relay(std::uint64_t now_ms) {
    if (squad_relay_.empty()
        || now_ms < last_squad_relay_sweep_ms_ + kSquadRelaySweepEveryMs) {
        return;
    }
    last_squad_relay_sweep_ms_ = now_ms;
    for (auto it = squad_relay_.begin(); it != squad_relay_.end();) {
        if (now_ms - it->second.created_ms >= kSquadRelayRetentionMs) {
            it = squad_relay_.erase(it);
        } else {
            ++it;
        }
    }
}

void M1LinkServerImpl::handle_squad_validation_request_frame(
    const std::string& peer, const std::uint8_t* data, std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::squad_validation_request), data, size, fields)
        || fields.size() != 5) {
        ++rejected_;
        return;
    }
    ++relay_validations_in_;
    // Relay dormant (Base peer unconfigured) = counted drop; the default
    // single-machine shape never reaches this handler (no cell sends 972 with
    // the flag off).
    if (config_.squad_base_peer.empty()) {
        ++relay_drops_;
        return;
    }
    const auto request_id = static_cast<std::uint64_t>(fields[0].integer);
    if (request_id == 0) {
        ++relay_drops_;  // 0 = reserved correlation key
        return;
    }
    // Association record + verbatim relay to the configured Base peer. Capacity-
    // capped like the gateway peer ledger (after a clear, unknown request ids are
    // counted drops).
    if (squad_relay_.size() >= kSquadRelayCap) {
        squad_relay_.clear();
    }
    squad_relay_[request_id] = SquadRelayEntry{peer, pump_now_ms_};
    if (!relay_squad_frame(config_.squad_base_peer,
                           id_of(MsgId::squad_validation_request), fields)) {
        ++relay_drops_;  // Base peer unknown / link not up (association kept; a
                         // re-issued id overwrites the entry)
    }
}

void M1LinkServerImpl::handle_squad_validation_reply_frame(
    const std::string& peer, const std::uint8_t* data, std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::squad_validation_reply), data, size, fields)
        || fields.size() != 5) {
        ++rejected_;
        return;
    }
    // Only the configured Base peer may supply verdicts (forged-sender drop face);
    // unknown/replayed request association = counted drop. Intake counts
    // accepted frames only (forged senders never pollute the observation face).
    if (config_.squad_base_peer.empty() || peer != config_.squad_base_peer) {
        ++relay_drops_;
        return;
    }
    ++relay_replies_in_;
    const auto request_id = static_cast<std::uint64_t>(fields[0].integer);
    const auto it = squad_relay_.find(request_id);
    if (it == squad_relay_.end()) {
        ++relay_drops_;
        return;
    }
    if (!relay_squad_frame(it->second.peer, id_of(MsgId::squad_validation_reply),
                           fields)) {
        ++relay_drops_;
    }
}

void M1LinkServerImpl::handle_squad_credential_frame(
    const std::string& peer, const std::uint8_t* data, std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::squad_credential_bundle), data, size, fields)
        || fields.size() != 11) {
        ++rejected_;
        return;
    }
    // Same sender gate + association route as the 973 face (one frame per
    // member, all keyed by the same request_id). Intake counts accepted
    // frames only (forged senders never pollute the observation face).
    if (config_.squad_base_peer.empty() || peer != config_.squad_base_peer) {
        ++relay_drops_;
        return;
    }
    ++relay_credentials_in_;
    const auto request_id = static_cast<std::uint64_t>(fields[0].integer);
    const auto it = squad_relay_.find(request_id);
    if (it == squad_relay_.end()) {
        ++relay_drops_;
        return;
    }
    if (!relay_squad_frame(it->second.peer, id_of(MsgId::squad_credential_bundle),
                           fields)) {
        ++relay_drops_;
    }
}

void M1LinkServerImpl::handle_cell_eval_result_frame(const std::string& peer, const std::uint8_t* data,
                                   std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::debug_eval_result), data, size, fields)
        || fields.size() != 4 || on_cell_eval_result_ == nullptr) {
        ++rejected_;
        return;
    }
    CellEvalResult res;
    res.eval_id = static_cast<std::uint64_t>(fields[0].integer);
    res.ok = fields[1].integer != 0;
    res.result = fields[2].text;
    res.error = fields[3].text;
    on_cell_eval_result_(peer, res);
}

void M1LinkServerImpl::handle_cell_rollout_reply_frame(const std::string& peer, const std::uint8_t* data,
                                     std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::module_rollout_reply), data, size, fields)
        || fields.size() != 7 || on_cell_rollout_reply_ == nullptr) {
        ++rejected_;
        return;
    }
    CellRolloutReply rep;
    rep.request_id = static_cast<std::uint64_t>(fields[0].integer);
    rep.op = static_cast<std::int32_t>(fields[1].integer);
    rep.ok = fields[2].integer != 0;
    rep.state = static_cast<std::int32_t>(fields[3].integer);
    rep.window_faults = static_cast<std::uint64_t>(fields[4].integer);
    rep.module_version = static_cast<std::uint64_t>(fields[5].integer);
    rep.detail = fields[6].text;
    on_cell_rollout_reply_(peer, rep);
}

void M1LinkServerImpl::handle_cell_drain_reply_frame(const std::string& peer, const std::uint8_t* data,
                                   std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::world_drain_reply), data, size, fields)
        || fields.size() != 6 || on_cell_drain_reply_ == nullptr) {
        ++rejected_;
        return;
    }
    CellDrainReply rep;
    rep.request_id = static_cast<std::uint64_t>(fields[0].integer);
    rep.op = static_cast<std::int32_t>(fields[1].integer);
    rep.ok = fields[2].integer != 0;
    rep.state = static_cast<std::int32_t>(fields[3].integer);
    rep.active_instances = static_cast<std::uint64_t>(fields[4].integer);
    rep.detail = fields[5].text;
    on_cell_drain_reply_(peer, rep);
}

void M1LinkServerImpl::handle_cell_intent_ack_frame(const std::string& peer, const std::uint8_t* data,
                                  std::size_t size) {
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(id_of(MsgId::cell_intent_ack), data, size, fields)
        || fields.size() != 3 || on_cell_intent_ack_ == nullptr) {
        ++rejected_;
        return;
    }
    CellIntentAck ack;
    ack.request_id = static_cast<std::uint64_t>(fields[0].integer);
    ack.code = static_cast<std::int32_t>(fields[1].integer);
    ack.message = fields[2].text;
    on_cell_intent_ack_(peer, ack);
}

void M1LinkServerImpl::handle_envelope_frame(const std::string& peer,
                           std::uint16_t /*msg_id*/, const std::uint8_t* data,
                           std::size_t size) {
    trace::EnvelopeFields env;
    if (!trace::unpack_envelope(data, size, env)) {
        ++rejected_;
        return;
    }
    // Inner payload is self-identifying (u16 LE id + contract payload); non-intent-family inner = rejected
    // count - this face admits only the intent family (inner types such as RouteControl belong to their own wiring batch).
    std::uint16_t inner_id = 0;
    const std::uint8_t* body = nullptr;
    std::size_t body_size = 0;
    if (!trace::split_payload(env.payload, inner_id, body, body_size)) {
        ++rejected_;
        return;
    }
    std::vector<wire::FieldValue> fields;
    if (!wire::decode_payload(inner_id, body, body_size, fields)) {
        ++rejected_;
        return;
    }
    IntentEnvelope intent;
    if (!build_legacy_intent(inner_id, fields, intent)) {
        ++rejected_;
        return;
    }
    // Multi-gateway peer routing (L125 case 1): ingress intent records session/request -> gateway peer
    // by peer self-name (downstream/acks are forwarded via the owning gateway).
    record_intent_peer(intent.session_id, intent.request_id, peer);
    if (env.trace.has_trace()) {
        intent.trace = env.trace;  // flags propagate with the envelope; downstream does not re-sample
    }
    intent.received_ms = trace::now_ms();
    ++received_;
    if (on_intent_raw_) {
        // Slice 2 intent-family forward seam: hand the raw 932 packed envelope to the host
        // (forwarded to the registered cell when World has no embedded kernel; embedded form does not use this face).
        on_intent_raw_(std::vector<std::uint8_t>(data, data + size));
    }
    if (on_intent_) {
        on_intent_(std::move(intent));
    }
}


} // namespace world_app

#endif // !_WIN32

