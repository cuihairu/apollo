#pragma once

// Settlement dedup credential store (P2-4 "durable commit of reward and settlement dedup credentials"): the
// persistent side beyond the ledger's in-memory markers -- every posting commits its credential before
// submitting the business request; after a process restart credentials can be loaded back into the ledger,
// replay never double-posts, and terminal states are reclaimable.
//
// Directory = settlements/ under the World data domain; one settlement_<party>.cred file per squad, with
// lines "<player> <score>" (human-inspectable, zero parsing dependencies); writes use tmp + rename for atomic
// replacement (on Windows an overwrite rename onto an existing target always fails, so delete first then
// replace). Lifecycle: commit on posting -> erase at terminal teardown -> ingest on restart -> write back when
// opening a new ledger. Concurrency contract matches the ledger (single-threaded posting domain, serialized
// along with subsequent entries).

#include <cstdint>
#include <string>
#include <unordered_map>

namespace squad_instance {

class SettlementCredentialStore {
public:
    // squad -> (player -> posted score)
    using Marks = std::unordered_map<std::uint64_t,
                                     std::unordered_map<std::uint64_t, std::int64_t>>;

    explicit SettlementCredentialStore(std::string dir);

    // Idempotent commit: repeating the same value for the same (squad, player) has no side effects.
    // false = not durably committed (directory cannot be created / write failed) -- the ledger keeps the
    // entry pending instead of posting it.
    bool record_applied(std::uint64_t party_id, std::uint64_t player_id,
                        std::int64_t score);

    // Credential reclamation: called when an instance reaches its terminal state. Returns true even if the
    // credential is absent (it is already gone).
    bool erase(std::uint64_t party_id);

    // Full load (restart surface): dirty lines / unknown extensions are skipped, parseable lines are kept.
    [[nodiscard]] Marks load_all() const;

private:
    [[nodiscard]] std::string path_for(std::uint64_t party_id) const;
    [[nodiscard]] bool write_marks(std::uint64_t party_id,
                                   const std::unordered_map<std::uint64_t, std::int64_t>& marks) const;

    std::string dir_;
};

}  // namespace squad_instance
