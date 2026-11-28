#pragma once

// Instance-offload wire surface + transport seam (P3-1 batch 2: offload
// skeleton · memory-stub transition, docs/design/battle-instance-offload
// §5 ruled decision (b)).
//
// Envelope discipline (net-abstraction §7 "envelope and contract converge"):
// the message identity exists exactly once — the generated MsgId from
// apollo_contract.h (the internal-domain 919-923 replica-instance family,
// already in the contract batch); this file hand-writes no second copy of the
// protocol numbers; payload encoding writes/reads field by field in contract
// field order as little-endian (wire discipline same as discovery: no
// memcpy of structs, guarding against alignment/endianness drift).
//
// Transport boundary: this file defines only the envelope/payload and the
// IOffloadTransport seam, no sockets — swapping the substrate when the M1
// in-house kernel is ready means swapping the IOffloadTransport
// implementation (§5 ruling cost: one substrate swap, lifecycle/wire surface
// untouched). MemoryOffloadTransport is the transition substrate itself
// (§5(b): same-machine pipe candidate forms pipe/shmem SPSC; synchronous
// direct calls during the skeleton phase).

#include "apollo_contract.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace apollo::game::battle::offload {

// ---- Contract identity pins (internal-domain replica-instance family; renumbering the family must pass these assertions) ----

static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::instance_spawn_request) == 919);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::instance_spawn_reply) == 920);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::battle_input) == 921);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::battle_state_sync) == 922);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::battle_result) == 923);

// ---- Payload structs (field order = contract 919-923 field order; type mapping follows kFields_*) ----

struct InstanceSpawnRequest {
    std::uint64_t instance_id = 0;
    std::uint64_t scene_id = 0;
    std::uint64_t map_id = 0;
    std::int32_t tick_interval_ms = 0;  // instance's own tick cadence (20-50ms configurable, §2 adaptation seam 2)
    std::int32_t participant_count = 0; // expected combat scale (resource tier)
    std::string spawn_args;             // launch parameters (process template and command line)
};

struct InstanceSpawnReply {
    std::uint64_t instance_id = 0;
    bool accepted = false; // ack-on-accept (ADR-017: reply at the acceptance point, not a ready signal)
    std::string error_message;
};

struct BattleInputMsg {
    std::uint64_t instance_id = 0;
    std::uint64_t player_id = 0;
    std::int64_t tick = 0;             // instance tick-axis tick number (independent of the Zone axis, §6)
    std::vector<std::int64_t> opcodes; // opcode sequence (semantics carried by BattleInput.opcodes)
};

struct BattleStateSync {
    std::uint64_t instance_id = 0;
    std::int64_t tick = 0;
    std::uint64_t snapshot_seq = 0;    // projection watermark (same source as the attribute-sync seq discipline)
    std::vector<std::int64_t> players; // combatants included in the projection this frame
    std::vector<std::uint8_t> payload; // volatile-state projection encoding (settled by battle-determinism; empty during the skeleton phase)
};

struct BattleResult {
    std::uint64_t instance_id = 0;
    std::int64_t tick = 0;                // settlement tick number (instance tick axis)
    std::int64_t replay_hash = 0;         // event hash chain tail (battle_replay, cross-machine replay validation)
    std::vector<std::int64_t> player_ids; // per-player payout (parallel to scores)
    std::vector<std::int64_t> scores;     // on_reward(player_id, score) payload (IRewardSink semantics)
};

// Envelope (§5 "envelope and contract converge"): id taken from the generated
// MsgId; wire shape = u16 id + payload (self-describing — swapping the
// substrate does not change the envelope surface).
struct OffloadEnvelope {
    apollo::contract::gen::MsgId msg{};
    std::vector<std::uint8_t> payload;
};

// ---- Field-by-field little-endian encode/decode (discipline same as discovery wire) ----
// Encode: u32/u64 byte-wise little-endian; bool 1B; string/bytes = u32 length +
// raw bytes; int64[] = u32 element count + 8B per element.
// Decode: truncation / trailing bytes → false (reject the whole frame, no guessing).
std::vector<std::uint8_t> encode(const InstanceSpawnRequest&);
std::vector<std::uint8_t> encode(const InstanceSpawnReply&);
std::vector<std::uint8_t> encode(const BattleInputMsg&);
std::vector<std::uint8_t> encode(const BattleStateSync&);
std::vector<std::uint8_t> encode(const BattleResult&);

bool decode(const std::vector<std::uint8_t>& wire, InstanceSpawnRequest& out);
bool decode(const std::vector<std::uint8_t>& wire, InstanceSpawnReply& out);
bool decode(const std::vector<std::uint8_t>& wire, BattleInputMsg& out);
bool decode(const std::vector<std::uint8_t>& wire, BattleStateSync& out);
bool decode(const std::vector<std::uint8_t>& wire, BattleResult& out);

// Replica-instance family check (envelope id admission: reject whole frames with out-of-family ids)
bool is_offload_msg(apollo::contract::gen::MsgId msg);

std::vector<std::uint8_t> encode_envelope(const OffloadEnvelope& envelope);
// Unpack: id must belong to the replica-instance family (payload validity is
// checked by the type-specific decode)
bool decode_envelope(const std::vector<std::uint8_t>& wire, OffloadEnvelope& out);

// ---- Transport seam (the decoupling point in §5's dependency order) ----

// One-way delivery. Single-thread discipline (same as the discovery directory
// side): all send/deliver calls are pumped by the driver thread; the
// implementation starts no internal threads and depends on no clock.
class IOffloadTransport {
public:
    virtual ~IOffloadTransport() = default;
    virtual bool send(const OffloadEnvelope& envelope) = 0;
};

// Memory-stub substrate (§5(b) transition): the attached peer's sink is called
// directly, no queue no buffering — queue/backpressure semantics arrive with
// the real transport and are not pre-provisioned in the stub. send rejects when
// the peer has no sink attached.
class MemoryOffloadTransport : public IOffloadTransport {
public:
    using Sink = std::function<void(const OffloadEnvelope&)>;
    void attach(Sink sink) { sink_ = std::move(sink); }
    bool send(const OffloadEnvelope& envelope) override {
        if (!sink_) {
            return false;
        }
        sink_(envelope);
        return true;
    }

private:
    Sink sink_;
};

} // namespace apollo::game::battle::offload
