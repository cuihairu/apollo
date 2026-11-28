#include "world_app/world_app.hpp"
#include <chrono>

namespace world_app {

namespace {

// steady monotonic milliseconds (timestamp domain for in-flight correlation
// accounts; the same monotonic domain as cellExpiryMs).
std::uint64_t steady_now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

constexpr std::size_t kM1EvalBacklogMax = 64;
} // namespace

//==============================================================================
// M1 admin-command relay (944/952/956 acceptance forwarding + 945/953/957/929
// return-path accounting + in-flight correlation account revocation and
// expiry sweep)
//==============================================================================

void WorldApp::dropCellReplyAccountsForPeer(const std::string& peer) {
    // In-flight correlation account revocation (same context as the L101
    // disconnect-suspect slice): once the target cell disconnects, a receipt
    // never arrives - match on cell_peer to revoke the accounts and reply
    // explicitly with the "cell link lost" error instead of leaving the caller
    // hanging silently (the eval/rollout/drain accounts share this shape).
    // Entries in the accounts are meant to reference the target cell anyway;
    // entries whose peer does not match are kept (another cell's link is not
    // dragged in).
    auto drop = [&](auto& map, auto&& reply_fn) {
        for (auto it = map.begin(); it != map.end();) {
            if (it->second.cell_peer == peer) {
                reply_fn(it->second.fleetctl_peer, it->first);
                it = map.erase(it);
            } else {
                ++it;
            }
        }
    };
    drop(evalReplyPeers_, [this](const std::string& fp, std::uint64_t id) {
        sendM1EvalReply(fp, id, false, "", "cell link lost");
    });
    drop(rolloutReplyPeers_, [this](const std::string& fp, std::uint64_t id) {
        if (m1Link_) {
            m1Link_->sendModuleRolloutReply(fp, id, 0, false, -1, 0, 0,
                                            "cell link lost");
        }
    });
    drop(drainReplyPeers_, [this](const std::string& fp, std::uint64_t id) {
        if (m1Link_) {
            m1Link_->sendWorldDrainReply(fp, id, 0, false, 0, 0,
                                         "cell link lost");
        }
    });
}

void WorldApp::sweepExpiredCellReplyAccounts(std::uint64_t now_ms) {
    // Expiry sweep (every management pump tick, same contract as the registry
    // driveCellRegistry): revoke the account if a cell receipt has not arrived
    // within cellExpiryMs (cell death / receipt lost - the disconnect surface
    // already revokes those; this surface is the backstop for link-level
    // failures that hang without ever replying). 0 = never expires (same
    // contract as the registry surface).
    if (config_.cellExpiryMs == 0) {
        return;
    }
    auto sweep = [&](auto& map, auto&& reply_fn) {
        for (auto it = map.begin(); it != map.end();) {
            if (now_ms - it->second.sent_at_ms > config_.cellExpiryMs) {
                reply_fn(it->second.fleetctl_peer, it->first);
                it = map.erase(it);
            } else {
                ++it;
            }
        }
    };
    sweep(evalReplyPeers_, [this](const std::string& fp, std::uint64_t id) {
        sendM1EvalReply(fp, id, false, "", "eval reply timeout");
    });
    sweep(rolloutReplyPeers_, [this](const std::string& fp, std::uint64_t id) {
        if (m1Link_) {
            m1Link_->sendModuleRolloutReply(fp, id, 0, false, -1, 0, 0,
                                            "rollout reply timeout");
        }
    });
    sweep(drainReplyPeers_, [this](const std::string& fp, std::uint64_t id) {
        if (m1Link_) {
            m1Link_->sendWorldDrainReply(fp, id, 0, false, 0, 0,
                                         "drain reply timeout");
        }
    });
}

void WorldApp::onM1DebugEval(const std::string& peer, const DebugEvalRequest& request) {
    // 944 acceptance (§7.1 attach transport; management pump context): slice-2
    // forwarding - World only carries admin commands; the debug eval is sent
    // back down the registered cell connection, and the cell host replies with
    // 945 once it has processed it (onCellEvalResult routes the reply back to
    // the original fleetctl peer). No qualified cell = immediate receipt.
    if (request.eval_id == 0) {
        return;  // 0 reserved (admin correlation key absent; the rejection path grants none)
    }
    if (evalReplyPeers_.size() >= kM1EvalBacklogMax) {
        sendM1EvalReply(peer, request.eval_id, false, "", "eval backlog full");
        return;
    }
    const auto cell_peer = firstRegisteredCellPeer();
    if (cell_peer.empty()
        || !m1Link_->sendCellDebugEvalRequest(cell_peer, request)) {
        sendM1EvalReply(peer, request.eval_id, false, "", "simulation not hosted");
        return;
    }
    evalReplyPeers_[request.eval_id] = PendingCellReply{
        peer, cell_peer, steady_now_ms()};
}

void WorldApp::onM1ModuleRollout(const std::string& peer,
                                 const ModuleRolloutRequest& request) {
    // 952 acceptance: slice-2 forwarding - World only carries admin commands;
    // the module delivery is sent back down the registered cell connection, and
    // the cell host replies with 953 once it has processed it
    // (onCellRolloutReply routes the reply back to the original fleetctl peer).
    // No qualified cell = immediate receipt.
    if (request.request_id == 0) {
        return;
    }
    const auto cell_peer = firstRegisteredCellPeer();
    if (cell_peer.empty()
        || !m1Link_->sendCellModuleRolloutRequest(cell_peer, request)) {
        m1Link_->sendModuleRolloutReply(peer, request.request_id, request.op,
                                        false, -1, 0, 0,
                                        "script runtime not ready");
        return;
    }
    rolloutReplyPeers_[request.request_id] = PendingCellReply{
        peer, cell_peer, steady_now_ms()};
}

void WorldApp::onM1WorldDrain(const std::string& peer,
                              const WorldDrainRequest& request) {
    // 956 acceptance: slice-2 forwarding - World only carries admin commands;
    // the drain command is sent back down the registered cell connection, and
    // the cell host replies with 957 once it has processed it (onCellDrainReply
    // routes the reply back to the original fleetctl peer). No qualified cell =
    // immediate receipt.
    if (request.request_id == 0) {
        return;
    }
    const auto cell_peer = firstRegisteredCellPeer();
    if (cell_peer.empty()
        || !m1Link_->sendCellWorldDrainRequest(cell_peer, request)) {
        m1Link_->sendWorldDrainReply(peer, request.request_id, request.op,
                                     false, 0, 0, "squad service not ready");
        return;
    }
    drainReplyPeers_[request.request_id] = PendingCellReply{
        peer, cell_peer, steady_now_ms()};
}

void WorldApp::sendM1EvalReply(const std::string& peer, std::uint64_t eval_id, bool ok,
                                 const std::string& result, const std::string& error) {
    if (m1Link_) {
        m1Link_->sendEvalResult(peer, eval_id, ok, result, error);
    }
}

void WorldApp::onCellEvalResult(const std::string& /*peer*/,
                                const CellEvalResult& result) {
    // Slice-2 forwarding accounting: the cell host replies with 945 (via the
    // registered connection), correlate by eval_id back to the original
    // fleetctl/admin peer and route the reply there. Missing/unknown correlation
    // key = silent drop (best-effort surface).
    const auto it = evalReplyPeers_.find(result.eval_id);
    if (it == evalReplyPeers_.end()) {
        return;
    }
    sendM1EvalReply(it->second.fleetctl_peer, result.eval_id, result.ok, result.result,
                    result.error);
    evalReplyPeers_.erase(it);
}

void WorldApp::onCellRolloutReply(const std::string& /*peer*/,
                                  const CellRolloutReply& reply) {
    const auto it = rolloutReplyPeers_.find(reply.request_id);
    if (it == rolloutReplyPeers_.end() || !m1Link_) {
        return;
    }
    m1Link_->sendModuleRolloutReply(it->second.fleetctl_peer, reply.request_id, reply.op,
                                    reply.ok, reply.state, reply.window_faults,
                                    reply.module_version, reply.detail);
    rolloutReplyPeers_.erase(it);
}

void WorldApp::onCellDrainReply(const std::string& /*peer*/,
                                const CellDrainReply& reply) {
    const auto it = drainReplyPeers_.find(reply.request_id);
    if (it == drainReplyPeers_.end() || !m1Link_) {
        return;
    }
    m1Link_->sendWorldDrainReply(it->second.fleetctl_peer, reply.request_id, reply.op,
                                 reply.ok, reply.state, reply.active_instances,
                                 reply.detail);
    drainReplyPeers_.erase(it);
}

void WorldApp::onCellIntentAck(const std::string& /*peer*/,
                               const CellIntentAck& ack) {
    // Slice-2 intent-forwarding return path: the cell host's 929 is forwarded
    // to the gateway via gateway_link() (sendIntentAck already routes by
    // gateway_link). Correlation key 0 = silent on the rejection path.
    if (m1Link_ && ack.request_id != 0) {
        m1Link_->sendIntentAck(ack.request_id, ack.code, ack.message);
    }
}

} // namespace world_app
