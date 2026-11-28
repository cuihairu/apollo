#pragma once

// World-side execution position projection publisher (L115 position projection
// first slice, contract 968): the World management pump calls publish() at the
// assignment-change commit point (journal A/R rows already durable), and the
// client sends 968 entries one by one over the link dialed to the same address
// the login service registered (fire-and-forget; watermark idempotency is the
// adjudication carrier; no receipt face).
//
// Replay discipline (D05 §1.2 directory rebuild on restart): a kUp transition
// (first connect and reconnect after link loss) replays the full mirror — the
// mirror is maintained entry by entry by publish (claim inserts a row /
// tombstone erases one) and equals the World's current committed view;
// convergence of gaps left by directory restarts or link loss is guaranteed by
// same-version idempotency (replays never double-account). Mirror before link:
// publish before start only records the mirror without sending; the kUp replay
// back-fills the sends — the World restart window (start before the link is
// dialed through) is covered by the first-connect replay.
//
// Thread discipline: same thread as the WorldApp management pump — publish
// (assignment/release path, management pump context) and pump (the pump beat
// hooked by main via set_manager_pre_tick) are serialized on one thread, so the
// class takes no lock; state() is read on the same thread (tests/hosts on the
// same beat). Mirror seeding: on WorldApp startup's first beat, publish replays
// the committed assignments loaded from the journal (same thread).
//
// The factory closes out the POSIX real implementation / Windows null stub
// (start false = face off); consumers are never polluted by #if (the null stub
// still records the mirror in publish; a failed send = face off).

#include <cstdint>
#include <memory>
#include <string>

namespace world_app {

struct M1PositionProjectionConfig {
    // Address the login service accepts registrations at (same address as the
    // 964 dial; empty host / port 0 = face off).
    std::string login_host;
    std::uint16_t login_port = 0;
    // World number of the projection source (968 world_id; 0 = loud assembly
    // refusal — no publish without an identity).
    std::int32_t world_id = 0;
    // Contract route-table JSON (empty path = loud assembly failure, no
    // implicit fallback).
    std::string route_json;
    // Self-reported link name (empty = derive "world-proj-<world_id>";
    // kept as a separate link from the 964 registration link, each dialing and
    // reconnecting independently, without dragging the other along).
    std::string self_name;
};

// Snapshot of the publish ledger (written in management pump context; read on
// the same thread by tests/hosts).
struct M1PositionProjectionState {
    std::uint64_t sent = 0;     // 968 send count (direct publish sends + kUp replay accumulation)
    std::uint64_t replays = 0;  // count of full replays on kUp transitions
    std::uint64_t mirrored = 0; // mirror entry count (current committed view)
};

class M1PositionProjectionClient {
public:
    virtual ~M1PositionProjectionClient() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Host pump (management pump thread): link progression + full mirror
    // replay on kUp transitions.
    virtual void pump(std::uint64_t now_ms) = 0;

    virtual bool linkUp() const = 0;

    // Publish a committed assignment: claim = cell_id≠0 and ready=true;
    // release tombstone = cell_id=0 and ready=false (mirror erasure + directory
    // erasure face). management_epoch shares its source with 962 (World
    // management epoch, passed through frame by frame). topology_version =
    // layout epoch (L120 topology producer wiring, carried by 968; 0 =
    // undeclared). cell_host/cell_port = M1 listening endpoint of the owning
    // cell (L122 gateway direct-connect endpoint discovery face, carried by
    // 968; same source as the 960 host/port — carried on claims, empty string/0
    // on tombstones; 0 = undeclared). The mirror is still recorded when not
    // started (the kUp replay back-fills the sends).
    virtual void publish(std::uint64_t space_id, std::uint64_t cell_id,
                         std::uint64_t assignment_version,
                         std::uint64_t topology_version,
                         std::uint64_t management_epoch,
                         const std::string& cell_host, std::uint32_t cell_port,
                         bool ready) = 0;

    virtual M1PositionProjectionState state() const = 0;
};

// Factory: POSIX real implementation / Windows null stub (start false = face
// off).
std::unique_ptr<M1PositionProjectionClient> makeM1PositionProjectionClient(
    M1PositionProjectionConfig config);

} // namespace world_app
