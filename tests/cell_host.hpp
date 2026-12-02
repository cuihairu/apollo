#pragma once

// Slice 3 test host: standalone execution end (CellApp) + register client + M1
// transport pump.
//
// WorldApp only carries the management face; when integration tests need to
// simulate a host, this wiring reproduces the production shape: the cell dials
// World to register, World forwards intents/admin commands back over the register
// connection; downlink and deferred replies return over the same register
// connection, and World then forwards to the gateway.
#include "world_app/cell_app.hpp"
#include "world_app/cell_register_client.hpp"
#include "world_app/m1_link_server.hpp"
#include "apollo/script/module_rollout.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>

namespace cell_test {

struct CellLinkEgress final : public world_app::IM1Egress {
    world_app::M1LinkServer* link = nullptr;
    world_app::CellRegisterClient* register_client = nullptr;
    world_app::M1LinkServer* world_link = nullptr;
    // Kernel downlink emit counter (D24 timeline observation face): +1 per
    // deliverToClient egress call — whether the link actually delivers is
    // irrelevant (calls still happen and fail during a disconnect). Freeze stops
    // advancement = the counter stops (external side effects are pinned at the
    // freeze instant); a verified unfreeze = the counter resumes.
    std::atomic<std::uint64_t> deliver_count{0};

    void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                           const std::vector<std::uint8_t>& payload) override {
        deliver_count.fetch_add(1, std::memory_order_relaxed);
        if (world_link) {
            // Downlink is forwarded to the gateway through the World M1 endpoint
            // (the production cell host goes back to World over the register
            // connection, and World forwards via gateway_link(); the test cell has
            // no direct gateway link, so the World endpoint stands in).
            world_link->sendClientDeliver(session_id, gateway_id, payload);
        } else if (link) {
            link->sendClientDeliver(session_id, gateway_id, payload);
        }
    }
    void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                       const std::string& message) override {
        if (register_client) {
            register_client->sendIntentAck(request_id, code, message);
        }
    }
    void sendSquadValidationRequest(std::uint64_t request_id, std::uint64_t party_id,
                                    std::uint64_t instance_id, std::uint64_t cell_id,
                                    const std::string& members_csv) override {
        // 972 upstream (acceptance-reroute batch): rides the registration
        // connection like the other cell→World returns.
        if (register_client) {
            register_client->sendSquadValidationRequest(request_id, party_id,
                                                        instance_id, cell_id,
                                                        members_csv);
        }
    }
};

struct CellHost {
    world_app::WorldAppConfig config;
    std::unique_ptr<world_app::CellApp> cell;
    CellLinkEgress egress;
    std::unique_ptr<world_app::M1LinkServer> link;
    std::unique_ptr<world_app::CellRegisterClient> register_client;
    world_app::M1LinkServer* world_link = nullptr;
    std::unique_ptr<apollo::script::ModuleRollout> module_rollout;
    std::string last_rollout_name;
    // 944 debug eval in-flight ledger (scene_id -> set of eval_ids; collected at
    // post_tick, same shape as the original embedded WorldApp form).
    std::map<std::uint64_t, std::set<std::uint64_t>> eval_pending;
    std::int32_t drain_state = 0;
    std::uint64_t drain_deadline_ms = 0;
    std::string drain_detail;
    // Explicit scene-change observation face (L135/D15 real-chain verification):
    // the cell's scene table has a single writer — the kernel thread — so a direct
    // read from the test thread is a data race; post_tick (i.e. the kernel thread)
    // samples the Space of the tracked player and publishes it atomically (same
    // discipline as reportedReady/reportedLoad). observedPlayer_ = 0 means untracked
    // (no sampling, no publishing).
    std::atomic<std::uint64_t> observedPlayer_{0};
    std::atomic<std::uint64_t> observedSpace_{0};
    void observe_player_space(std::uint64_t player_id) {
        observedPlayer_.store(player_id, std::memory_order_release);
    }
    std::uint64_t observed_space() const {
        return observedSpace_.load(std::memory_order_acquire);
    }
    // Dynamic-creation allocation observation face (L134 dynamic-creation
    // allocation path batch): the single-space host samples — post_tick (the
    // kernel thread) reading the scene table is legal, published atomically (the
    // test thread never reads it directly). watchedSpace_ = 0 means untracked.
    std::atomic<std::uint64_t> watchedSpace_{0};
    std::atomic<bool> watchedSpaceHosted_{false};
    void watch_hosts_space(std::uint64_t space_id) {
        watchedSpace_.store(space_id, std::memory_order_release);
    }
    bool watched_hosts_space() const {
        return watchedSpaceHosted_.load(std::memory_order_acquire);
    }
    // Freeze/unfreeze counter (D24 timeline observation face): the production
    // wiring (freeze listener -> set_frozen(true); readmit listener ->
    // set_frozen(false)) is hooked up with start(); counting happens on trigger —
    // a test assertion face for the real-chain link-grace-expiry / verified-unfreeze
    // moments.
    std::atomic<int> freeze_count{0};
    std::atomic<int> readmit_count{0};

    bool start(std::uint16_t world_m1_port, std::uint64_t cell_id = 21,
               std::uint16_t port = 0,
               world_app::M1LinkServer* world_m1_link = nullptr) {
        world_link = world_m1_link;
        if (config.host.empty()) {
            config.host = "127.0.0.1";
        }
        // The cell's own listening port is decided by the port argument (0 = kernel
        // allocated); the config default (9101) never takes effect implicitly — the
        // port face of the test and production topologies is covered explicitly.
        config.m1Port = port;
        config.m1RouteJson = config.m1RouteJson.empty()
                                 ? "sdks/cpp/generated/contract_route.json"
                                 : config.m1RouteJson;
        if (config.registerHost.empty()) {
            config.registerHost = "127.0.0.1";
        }
        config.registerPort = world_m1_port;
        config.cellId = cell_id;
        if (config.tickRateMs == 0) {
            config.tickRateMs = 20;
        }
        cell = std::make_unique<world_app::CellApp>(config);
        egress.register_client = nullptr;
        egress.link = nullptr;
        egress.world_link = world_m1_link;
        cell->set_egress(&egress);
        cell->set_pre_tick([this](std::uint64_t now_ms) {
            if (link) {
                link->pump(now_ms);
            }
            if (register_client) {
                auto* squads = cell->squadInstanceService();
                register_client->setReportedDrainState(
                    squads != nullptr && squads->draining() ? 1 : 0);
                const auto cap = cell->intentQueueCap();
                register_client->setReportedLoad(
                    cap == 0 ? 0 : static_cast<std::int32_t>(std::min(
                                          std::size_t{100},
                                          cell->pendingIntentCount() * 100 / cap)));
                register_client->setReportedReady(!cell->frozen());
                register_client->pump(now_ms);
            }
        });
        cell->set_post_tick([this](double) {
            // 944 eval collection (in-flight evals already executed at the Scene tick
            // boundary — replies go back as 945 over the register connection -> World
            // -> fleetctl peer, same shape as the original WorldApp
            // drainDebugEvalResults).
            for (auto it = eval_pending.begin(); it != eval_pending.end();) {
                auto* scene = cell->find_scene(it->first);
                if (scene == nullptr) {
                    it = eval_pending.erase(it);
                    continue;
                }
                for (const auto& r : scene->drain_debug_eval_results()) {
                    const auto peer = it->second.find(r.id);
                    if (peer == it->second.end()) {
                        continue;
                    }
                    it->second.erase(peer);
                    world_app::CellDebugEvalResult reply;
                    reply.eval_id = r.id;
                    reply.ok = r.ok;
                    reply.result = r.ok ? r.result : "";
                    reply.error = r.ok ? "" : r.result;
                    register_client->sendDebugEvalResult(reply);
                }
                if (it->second.empty()) {
                    it = eval_pending.erase(it);
                } else {
                    ++it;
                }
            }
            // Module rollout observation-window advancement (minimal test-host face;
            // the production cell host goes through reverse 953 via register_client,
            // with the observation window advancing on each tick).
            if (module_rollout) {
                auto* script = cell->script_runtime();
                if (script) {
                    for (const auto& name : {last_rollout_name}) {
                        if (!name.empty()) {
                            (void)script->call_module(name, "onTick");
                        }
                    }
                    const auto st = module_rollout->state();
                    if (st == apollo::script::RolloutState::kObserving) {
                        module_rollout->observe_target("cell");
                    } else if (st == apollo::script::RolloutState::kPromoting) {
                        for (const auto& k : module_rollout->pending_promote()) {
                            module_rollout->commit_target(k);
                        }
                    } else if (st == apollo::script::RolloutState::kRollingBack) {
                        for (const auto& k : module_rollout->pending_rollback()) {
                            module_rollout->rollback_target(k);
                        }
                    }
                }
            }
            // Remote-destroy acknowledgements (L134 two-cell reclaim confirmation
            // batch): at the tick boundary, take the emptied destroys enqueued by the
            // kernel thread and send each as 969 to World over the register connection
            // (same post_tick discipline as the production cell host; must run before
            // the drain early-return branch below).
            if (register_client) {
                for (const auto& space_id : cell->takeCompletedReclaims()) {
                    register_client->sendSpaceReclaim(space_id);
                }
            }
            // Explicit scene-change observation sampling (L135/D15 real-chain
            // verification): post_tick = kernel thread, so reading the scene table is
            // legal; publish atomically for the test thread (same discipline as
            // reportedReady; an untracked player = 0 is not sampled).
            if (const auto pid = observedPlayer_.load(std::memory_order_acquire);
                pid != 0) {
                observedSpace_.store(cell->space_of_player(pid),
                                     std::memory_order_release);
            }
            // Dynamic-creation allocation observation sampling (L134): same discipline
            // as observedSpace_ — the kernel thread reads the scene table and publishes
            // atomically; an untracked space is neither sampled nor published.
            if (const auto w = watchedSpace_.load(std::memory_order_acquire);
                w != 0) {
                watchedSpaceHosted_.store(cell->hosts_space(w),
                                          std::memory_order_release);
            }
            auto* squads = cell->squadInstanceService();
            if (squads == nullptr || drain_state != 1) {
                return;
            }
            if (squads->active_count() == 0) {
                drain_state = 2;
                drain_detail = "drained: all instances settled";
                return;
            }
            if (drain_deadline_ms == 0
                || world_app::steady_now_ms() < drain_deadline_ms) {
                return;
            }
            std::size_t force_stopped = 0;
            for (const auto& binding : squads->activeBindings()) {
                if (squads->abort(binding.party_id)
                    || squads->dismiss(binding.party_id)) {
                    ++force_stopped;
                }
            }
            if (squads->active_count() == 0) {
                drain_state = 2;
                drain_detail = "drained: deadline reached, "
                               + std::to_string(force_stopped)
                               + " instances force-aborted";
            }
        });
        link = world_app::makeM1LinkServer(
            world_app::M1LinkConfig{config.host, config.m1Port,
                                    config.m1RouteJson,
                                    config.m1AuthorityEpoch},
            [this](world_app::IntentEnvelope intent) {
                cell->onIntent(std::move(intent));
            });
        egress.link = link.get();
        // Downlink forwards via the World M1 endpoint (see CellLinkEgress::sendClientDeliver).
        world_link = nullptr;
        cell->start();
        if (!link->start()) {
            return false;
        }

        world_app::CellRegisterConfig rc;
        rc.world_host = config.registerHost;
        rc.world_port = config.registerPort;
        rc.cell_id = config.cellId;
        rc.advertise_host = config.host;
        rc.advertise_port = link->listenPort();
        rc.route_json = config.m1RouteJson;
        rc.heartbeat_ms = 500;
        rc.link_grace_ms = config.linkGraceMs;  // D24: grace window pass-through (default 15000)
        rc.capabilities = config.declaredCapabilities;  // L134: declared capability bits pass-through
        register_client = world_app::makeCellRegisterClient(std::move(rc));
        if (!register_client) {
            return false;
        }
        // 962 Space ownership-view application face (L134 two-cell reclaim
        // confirmation batch; same discipline as the production cell host):
        // ready=1 and assigned to this cell = create scene + cancel a stale pending
        // revoke; ready=0 or assigned to another cell = yield — only true ownership
        // enters the pending-revoke table (a cell that never claimed a Space must not
        // enter it empty on seeing another cell's assignment), and a remove_space
        // refusal while occupied keeps the route and retries next tick.
        register_client->setSpaceAssignListener(
            [this](const world_app::SpaceAssignRecord& rec) {
                if (!rec.ready || rec.assigned_cell_id != config.cellId) {
                    if (!cell->hosts_space(rec.space_id)) {
                        return;
                    }
                    cell->request_space_revoke(rec.space_id);
                    return;
                }
                cell->cancel_space_revoke(rec.space_id);
                cell->add_space(
                    rec.space_id,
                    world_app::space_descriptor_for(
                        config, rec.space_id,
                        world_app::declared_space_name(config, rec.space_id)));
            });
        // Control-plane loss freeze wiring (production-mirror half face added by the
        // D24 timeline batch; same discipline as production cell_main): grace expiry
        // or a rejected ruling -> the kernel freezes; unfreeze only rides on 961 review
        // acceptance. Existing cases are unaffected under the default 15000ms grace
        // (a short disconnect never enters the window).
        register_client->set_link_freeze_listener(
            [this](world_app::LinkFreezeReason) {
                cell->set_frozen(true);
                freeze_count.fetch_add(1, std::memory_order_relaxed);
            });
        register_client->set_readmit_listener([this] {
            cell->set_frozen(false);
            readmit_count.fetch_add(1, std::memory_order_relaxed);
        });
        register_client->set_intent_listener(
            [this](const std::vector<std::uint8_t>& payload) {
                world_app::IntentEnvelope intent;
                if (world_app::decodeEnvelopeIntent(payload, intent)) {
                    cell->onIntent(std::move(intent));
                }
            });
        // Squad validation relay intake (acceptance-reroute batch; production
        // mirror face): 973 closes the launch-pending entry, 976 enters the wire
        // credential into the admission face (callbacks fire in the pre-tick
        // pump context = kernel thread, the squad service's single-writer domain).
        register_client->set_squad_validation_listener(
            [this](const world_app::SquadValidationReplyRecord& record) {
                cell->onSquadValidationReply(record);
            });
        register_client->set_squad_credential_listener(
            [this](const world_app::SquadCredentialRecord& record) {
                cell->onSquadCredential(record);
            });
        register_client->set_world_drain_listener(
            [this](const world_app::CellWorldDrainRequest& request) {
                if (request.request_id == 0) {
                    return;
                }
                auto* squads = cell->squadInstanceService();
                world_app::CellWorldDrainReply reply;
                reply.request_id = request.request_id;
                reply.op = request.op;
                if (squads == nullptr) {
                    reply.ok = false;
                    reply.detail = "squad service not ready";
                } else if (request.op == 1) {
                    squads->set_drain(true);
                    if (drain_state == 0) {
                        drain_state = 1;
                        drain_deadline_ms =
                            request.deadline_s > 0
                                ? world_app::steady_now_ms()
                                      + static_cast<std::uint64_t>(request.deadline_s)
                                            * 1000U
                                : 0;
                    } else if (request.deadline_s > 0) {
                        const auto deadline =
                            world_app::steady_now_ms()
                            + static_cast<std::uint64_t>(request.deadline_s) * 1000U;
                        if (drain_deadline_ms == 0 || deadline < drain_deadline_ms) {
                            drain_deadline_ms = deadline;
                        }
                    }
                    reply.ok = true;
                    reply.state = drain_state;
                    reply.active_instances = squads->active_count();
                    reply.detail = "draining: "
                                   + std::to_string(squads->active_count())
                                   + " active instances settling";
                } else if (request.op == 2) {
                    reply.ok = true;
                    reply.state = drain_state;
                    reply.active_instances = squads->active_count();
                    reply.detail = drain_state == 2
                                       ? drain_detail
                                       : drain_state == 1
                                             ? "draining: "
                                               + std::to_string(squads->active_count())
                                               + " active instances settling"
                                             : std::string("serving");
                } else {
                    reply.ok = false;
                    reply.detail = "unknown op " + std::to_string(request.op);
                }
                register_client->sendWorldDrainReply(reply);
            });
        register_client->set_module_rollout_listener(
            [this](const world_app::CellModuleRolloutRequest& req) {
                if (req.request_id == 0) {
                    return;
                }
                auto* script = cell->script_runtime();
                auto reply = [&](bool ok, std::int32_t state, std::uint64_t faults,
                                 std::uint64_t version, const std::string& detail) {
                    world_app::CellModuleRolloutReply rep;
                    rep.request_id = req.request_id;
                    rep.op = req.op;
                    rep.ok = ok;
                    rep.state = state;
                    rep.window_faults = faults;
                    rep.module_version = version;
                    rep.detail = detail;
                    register_client->sendModuleRolloutReply(rep);
                };
                if (script == nullptr) {
                    reply(false, -1, 0, 0, "script runtime not ready");
                    return;
                }
                const auto state_of = [&]() -> std::int32_t {
                    return module_rollout
                               ? static_cast<std::int32_t>(module_rollout->state())
                               : 0;
                };
                const auto detail_of = [&]() -> std::string {
                    if (!module_rollout) {
                        return std::string("no rollout in flight");
                    }
                    const auto errs = module_rollout->errors();
                    return errs.empty() ? std::string("no errors")
                                        : errs[0];
                };
                switch (req.op) {
                    case 1: {
                        if (module_rollout == nullptr) {
                            module_rollout = std::make_unique<apollo::script::ModuleRollout>(
                                std::vector<apollo::script::RolloutTarget>{
                                    {"cell", script}});
                        }
                        apollo::script::RolloutModule mod;
                        mod.name = req.name;
                        mod.version = req.version;
                        mod.deps = [&] {
                            std::vector<std::string> out;
                            std::string tok;
                            for (const char c : req.deps) {
                                if (c == ',') {
                                    if (!tok.empty()) out.push_back(tok);
                                    tok.clear();
                                } else if (c != ' ' && c != '\t' && c != '\n'
                                           && c != '\r') {
                                    tok.push_back(c);
                                }
                            }
                            if (!tok.empty()) out.push_back(tok);
                            return out;
                        }();
                        mod.source = req.source;
                        const bool ok = module_rollout->prepare(
                            {mod}, {"cell"},
                            apollo::script::CanaryParams{req.observe_ticks,
                                                         req.fault_threshold});
                        // The driver name is only registered after commit succeeds
                        // (onTick applies to activated versions only — calling
                        // call_module early after prepare would fault on the uncommitted
                        // module, polluting the canary window and misjudging it as bad,
                        // triggering a wrong rollback).
                        reply(ok, state_of(), 0, script->module_version(req.name),
                              detail_of());
                        return;
                    }
                    case 2: {
                        if (module_rollout == nullptr) {
                            reply(false, 0, 0, script->module_version(req.name),
                                  "no rollout in flight");
                            return;
                        }
                        if (module_rollout->state() ==
                            apollo::script::RolloutState::kCanaryPending) {
                            module_rollout->commit_target("cell");
                        }
                        const bool ok = module_rollout->state() ==
                                        apollo::script::RolloutState::kObserving;
                        if (ok) {
                            last_rollout_name = req.name;
                        }
                        reply(ok, state_of(), 0,
                              script->module_version(req.name), detail_of());
                        return;
                    }
                    case 3: {
                        if (module_rollout == nullptr) {
                            reply(true, 0, 0, script->module_version(req.name),
                                  "no rollout in flight");
                            return;
                        }
                        if (module_rollout->state() ==
                            apollo::script::RolloutState::kCanaryPending) {
                            module_rollout.reset();
                            reply(true, 0, 0, script->module_version(req.name),
                                  "aborted: nothing committed");
                            return;
                        }
                        module_rollout->rollback_target("cell");
                        const bool rb_ok = module_rollout->state() ==
                                           apollo::script::RolloutState::kRolledBack;
                        reply(rb_ok, state_of(), 0,
                              script->module_version(req.name), detail_of());
                        return;
                    }
                    default: {
                        std::uint64_t faults = 0;
                        const auto st = module_rollout
                                            ? module_rollout->statuses()
                                            : std::vector<apollo::script::TargetStatus>{};
                        if (!st.empty()) {
                            faults = st[0].window_faults;
                        }
                        reply(true, state_of(), faults,
                              script->module_version(req.name), detail_of());
                        return;
                    }
                }
            });
        egress.register_client = register_client.get();
        register_client->set_debug_eval_listener(
            [this](const world_app::CellDebugEvalRequest& request) {
                if (request.eval_id == 0) {
                    return;
                }
                const auto scene_id = request.scene_id != 0
                                          ? request.scene_id
                                          : cell->default_scene_id();
                auto* scene = cell->find_scene(scene_id);
                if (scene == nullptr || !scene->script_attached()
                    || !scene->enqueue_debug_eval(request.eval_id,
                                                  request.source)) {
                    world_app::CellDebugEvalResult reply;
                    reply.eval_id = request.eval_id;
                    reply.ok = false;
                    reply.error = scene == nullptr || !scene->script_attached()
                                      ? "scene not attached"
                                      : "eval queue full";
                    register_client->sendDebugEvalResult(reply);
                    return;
                }
                eval_pending[scene_id].insert(request.eval_id);
            });
        (void)world_m1_port;
        const bool ok = register_client->start();
        if (!ok) {
        }
        return ok;
    }

    bool registered() const {
        return register_client && register_client->state().accepted;
    }

    world_app::CellRegisterClient& client() { return *register_client; }

    // L134: this cell's M1 listening endpoint (same source as the 960
    // advertise_host/port — carried by both the 968 projection and the 962
    // assignment; used for assertions/assembly).
    std::uint16_t listen_port() const {
        return link ? link->listenPort() : 0;
    }

    void set_world_link(world_app::M1LinkServer* wl) {
        egress.world_link = wl;
    }

    void pump_until_registered(int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(timeout_ms);
        while (!registered() && std::chrono::steady_clock::now() < deadline) {
            // The register pump is driven by the cell kernel thread's pre-tick hook
            // (single-thread discipline); the test thread only polls the observation
            // face and never pumps the register client manually (double pumping is a race).
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    squad_instance::SquadInstanceService* squads() {
        return cell ? cell->squadInstanceService() : nullptr;
    }

    std::uint64_t resolveIntentPlayer(std::uint64_t session_id) const {
        return cell ? cell->resolveIntentPlayer(session_id) : 0;
    }

    void stop() {
        // Shutdown order is the reverse of assembly: stop the kernel first (gate
        // close / tail sweep / join, with the pre-tick hook still driving the register
        // pump), then the register client and M1 endpoint — guaranteeing that the
        // register-client object accessed by the pre-tick hook is still alive after
        // the kernel join.
        if (cell) {
            cell->stop();
            cell.reset();
        }
        if (register_client) {
            register_client->stop();
            register_client.reset();
        }
        if (link) {
            link->stop();
            link.reset();
        }
    }
};

} // namespace cell_test
