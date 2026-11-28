// m1_link_server split unit (LAY-008): ack and command send face - 12 send* outbound wrappers
// (945/953/957 ack return, 929 intent ack forwarding, 961/966 register/retire acks,
// 962 Space assignment, 944/952/956 downstream commands, 939 client_deliver downstream, 932 raw forwarding),
// Reliable delivery discipline unchanged.
#include "m1_link_server_impl.hpp"

#if !defined(_WIN32)

namespace world_app {

// Multi-gateway peer routing records (L125 case 1): 932 ingress records session/request ->
// gateway peer by peer self-name. Session entries live as long as the session; request entries
// are one-shot (dropped after ack). Clear at capacity to prevent overflow (long-lived session
// churn face; after a clear, unknown keys fall back to gateway_link as a backstop).
void M1LinkServerImpl::record_intent_peer(std::uint64_t session_id,
                                          std::uint64_t request_id,
                                          const std::string& peer) {
    if (peer.empty()) {
        return;  // bad link during handshake has no name (framework does not account for it, same contract)
    }
    std::lock_guard<std::mutex> lock(peer_map_mutex_);
    if (session_id != 0) {
        if (session_peer_.size() >= kPeerMapCap) {
            session_peer_.clear();
        }
        session_peer_[session_id] = peer;
    }
    if (request_id != 0) {
        if (request_peer_.size() >= kPeerMapCap) {
            request_peer_.clear();
        }
        request_peer_[request_id] = peer;
    }
}

// Resolve the target gateway link from records: no record falls back to gateway_link()
// (single-gateway 1:1 backstop; failed multi-gateway endpoint-name disambiguation yields nullptr,
// same silent behavior as before).
link::InterServerLink* M1LinkServerImpl::resolve_gateway_peer(std::uint64_t key,
                                                              bool by_request) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || key == 0) {
        return by_request ? nullptr : gateway_link();
    }
    std::string peer;
    {
        std::lock_guard<std::mutex> lock(peer_map_mutex_);
        auto& m = by_request ? request_peer_ : session_peer_;
        auto it = m.find(key);
        if (it != m.end()) {
            peer = it->second;
            if (by_request) {
                m.erase(it);  // one-shot ack correlation key; drop after use
            }
        }
    }
    if (!peer.empty()) {
        return mgr->link(peer);
    }
    return gateway_link();
}

void M1LinkServerImpl::sendIntentAck(std::uint64_t request_id, std::int32_t code,
                   const std::string& message) {
    auto* link = resolve_gateway_peer(request_id, /*by_request=*/true);
    if (link == nullptr) {
        return;  // endpoint not wired = silent (callbacks must not fire before start)
    }
    std::vector<wire::FieldValue> fields(3);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = code;
    fields[2].text = message;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::cell_intent_ack), fields, payload)) {
        return;
    }
    // Reliable: acks must not be lost; queue while link is down, deliver exactly once on reconnect.
    // (InterServerLink::send wraps its own u16 id envelope - pass raw payload, no extra layer)
    (void)link->send(id_of(MsgId::cell_intent_ack), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendEvalResult(const std::string& peer, std::uint64_t eval_id, bool ok,
                    const std::string& result, const std::string& error) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || eval_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path (admin-timeout resend adjudication)
    }
    std::vector<wire::FieldValue> fields(4);
    fields[0].integer = static_cast<std::int64_t>(eval_id);
    fields[1].integer = ok ? 1 : 0;
    fields[2].text = result;
    fields[3].text = error;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::debug_eval_result), fields, payload)) {
        return;
    }
    // Reliable: acks must not be lost (same as sendIntentAck - queue on disconnect, deliver exactly once on reconnect).
    (void)link->send(id_of(MsgId::debug_eval_result), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendModuleRolloutReply(const std::string& peer, std::uint64_t request_id,
                            std::int32_t op, bool ok, std::int32_t state,
                            std::uint64_t window_faults,
                            std::uint64_t module_version,
                            const std::string& detail) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path (control-plane timeout resend adjudication)
    }
    std::vector<wire::FieldValue> fields(7);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = op;
    fields[2].integer = ok ? 1 : 0;
    fields[3].integer = state;
    fields[4].integer = static_cast<std::int64_t>(window_faults);
    fields[5].integer = static_cast<std::int64_t>(module_version);
    fields[6].text = detail;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::module_rollout_reply), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::module_rollout_reply), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                       const std::vector<std::uint8_t>& payload) {
    auto* link = resolve_gateway_peer(session_id, /*by_request=*/false);
    if (link == nullptr || payload.empty()) {
        return;  // endpoint not wired = silent (callbacks must not fire before start)
    }
    std::vector<wire::FieldValue> fields(3);
    fields[0].integer = static_cast<std::int64_t>(session_id);
    fields[1].integer = gateway_id;
    fields[2].bytes = payload;
    std::vector<std::uint8_t> packed;
    if (!wire::encode_payload(id_of(MsgId::client_deliver), fields, packed)) {
        return;
    }
    // Reliable: downstream must not be lost (queue on disconnect, deliver exactly once on reconnect; same as sendIntentAck).
    // (InterServerLink::send wraps its own u16 id envelope - pass raw payload, no extra layer)
    (void)link->send(id_of(MsgId::client_deliver), packed.data(), packed.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendWorldDrainReply(const std::string& peer, std::uint64_t request_id,                             std::int32_t op, bool ok, std::int32_t state,
                         std::uint64_t active_instances,
                         const std::string& detail) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path (control-plane timeout resend adjudication)
    }
    std::vector<wire::FieldValue> fields(6);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = op;
    fields[2].integer = ok ? 1 : 0;
    fields[3].integer = state;
    fields[4].integer = static_cast<std::int64_t>(active_instances);
    fields[5].text = detail;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::world_drain_reply), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::world_drain_reply), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendCellRegisterReply(const std::string& peer, std::uint64_t request_id,
                           bool accepted, std::int32_t code,
                           std::uint64_t management_epoch,
                           std::uint64_t assigned_cell_id,
                           const std::string& detail) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path (cell-timeout resend adjudication)
    }
    std::vector<wire::FieldValue> fields(6);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = accepted ? 1 : 0;
    fields[2].integer = code;
    fields[3].integer = static_cast<std::int64_t>(management_epoch);
    fields[4].integer = static_cast<std::int64_t>(assigned_cell_id);
    fields[5].text = detail;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::cell_register_reply), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::cell_register_reply), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendCellRetireReply(const std::string& peer, std::uint64_t request_id,
                         bool accepted, std::int32_t code,
                         std::int64_t management_epoch, std::uint64_t cell_id,
                         const std::string& detail) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path
    }
    std::vector<wire::FieldValue> fields(6);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = accepted ? 1 : 0;
    fields[2].integer = code;
    fields[3].integer = management_epoch;
    fields[4].integer = static_cast<std::int64_t>(cell_id);
    fields[5].text = detail;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::cell_retire_reply), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::cell_retire_reply), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendSpaceCreateReply(const std::string& peer,
                                            std::uint64_t request_id,
                                            std::uint64_t space_id,
                                            std::uint64_t cell_id,
                                            std::int32_t code) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path
    }
    std::vector<wire::FieldValue> fields(4);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = static_cast<std::int64_t>(space_id);
    fields[2].integer = static_cast<std::int64_t>(cell_id);
    fields[3].integer = code;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::space_create_reply), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::space_create_reply), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendSquadCapacityGrant(const std::string& peer,
                                              std::uint64_t request_id, bool granted,
                                              const std::string& reservation_id,
                                              std::uint64_t expires_at,
                                              std::int32_t code) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request_id == 0) {
        return;  // 0 is reserved (silent when the ack correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path
    }
    std::vector<wire::FieldValue> fields(5);
    fields[0].integer = static_cast<std::int64_t>(request_id);
    fields[1].integer = granted ? 1 : 0;
    fields[2].text = reservation_id;
    fields[3].integer = static_cast<std::int64_t>(expires_at);
    fields[4].integer = code;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::squad_capacity_grant), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::squad_capacity_grant), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

void M1LinkServerImpl::sendCellSpaceAssign(const std::string& peer, std::uint64_t assignment_version,
                         std::uint64_t management_epoch, std::uint64_t space_id,
                         std::uint64_t assigned_cell_id, bool ready) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr) {
        return;
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return;  // unknown peer = best-effort path (re-push rides the next admission tick)
    }
    std::vector<wire::FieldValue> fields(5);
    fields[0].integer = static_cast<std::int64_t>(assignment_version);
    fields[1].integer = static_cast<std::int64_t>(management_epoch);
    fields[2].integer = static_cast<std::int64_t>(space_id);
    fields[3].integer = static_cast<std::int64_t>(assigned_cell_id);
    fields[4].integer = ready ? 1 : 0;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::cell_space_assign), fields, payload)) {
        return;
    }
    (void)link->send(id_of(MsgId::cell_space_assign), payload.data(), payload.size(),
                     link::SendClass::kReliable);
}

bool M1LinkServerImpl::sendCellDebugEvalRequest(const std::string& peer,
                              const DebugEvalRequest& request) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request.eval_id == 0) {
        return false;  // 0 is reserved (silent when the correlation key is absent)
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return false;  // unknown peer = best-effort path (management-plane timeout resend adjudication)
    }
    std::vector<wire::FieldValue> fields(3);
    fields[0].integer = static_cast<std::int64_t>(request.eval_id);
    fields[1].integer = static_cast<std::int64_t>(request.scene_id);
    fields[2].text = request.source;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::debug_eval_request), fields, payload)) {
        return false;
    }
    // Reliable: management commands must not be lost (queue on disconnect, deliver exactly once on reconnect; same as 962).
    return link->send(id_of(MsgId::debug_eval_request), payload.data(),
                      payload.size(), link::SendClass::kReliable)
           == link::SendCode::kAccepted;
}

bool M1LinkServerImpl::sendCellModuleRolloutRequest(const std::string& peer,
                                  const ModuleRolloutRequest& request) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request.request_id == 0) {
        return false;  // 0 is reserved
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return false;
    }
    std::vector<wire::FieldValue> fields(8);
    fields[0].integer = static_cast<std::int64_t>(request.request_id);
    fields[1].integer = request.op;
    fields[2].text = request.name;
    fields[3].integer = static_cast<std::int64_t>(request.version);
    fields[4].text = request.deps;
    fields[5].text = request.source;
    fields[6].integer = static_cast<std::int64_t>(request.observe_ticks);
    fields[7].integer = static_cast<std::int64_t>(request.fault_threshold);
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::module_rollout_request), fields,
                              payload)) {
        return false;
    }
    return link->send(id_of(MsgId::module_rollout_request), payload.data(),
                      payload.size(), link::SendClass::kReliable)
           == link::SendCode::kAccepted;
}

bool M1LinkServerImpl::sendCellWorldDrainRequest(const std::string& peer,
                               const WorldDrainRequest& request) {
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || request.request_id == 0) {
        return false;  // 0 is reserved
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return false;
    }
    std::vector<wire::FieldValue> fields(3);
    fields[0].integer = static_cast<std::int64_t>(request.request_id);
    fields[1].integer = request.op;
    fields[2].integer = request.deadline_s;
    std::vector<std::uint8_t> payload;
    if (!wire::encode_payload(id_of(MsgId::world_drain_request), fields,
                              payload)) {
        return false;
    }
    return link->send(id_of(MsgId::world_drain_request), payload.data(),
                      payload.size(), link::SendClass::kReliable)
           == link::SendCode::kAccepted;
}

bool M1LinkServerImpl::sendCellIntentRaw(const std::string& peer,
                       const std::vector<std::uint8_t>& payload) {
    // Intent family forwarded verbatim (slice 2): payload = packed frame of 932 internal_envelope
    // (InterServerLink wraps its own u16 id; only the payload is passed here). Empty frame or
    // unknown peer = false (caller may immediately return 2001/2002).
    auto mgr = manager_.load(std::memory_order_acquire);
    if (!mgr || payload.empty()) {
        return false;
    }
    auto* link = mgr->link(peer);
    if (link == nullptr) {
        return false;
    }
    return link->send(id_of(MsgId::internal_envelope), payload.data(),
                      payload.size(), link::SendClass::kReliable)
           == link::SendCode::kAccepted;
}


} // namespace world_app

#endif // !_WIN32

