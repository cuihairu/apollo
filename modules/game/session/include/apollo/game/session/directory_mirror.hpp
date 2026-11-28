#pragma once

// Cross-process mirror of the online directory (G-1 closeout batch increment ②; the G-1 plane
// skeleton for session-and-online-directory §5/§7/§8).
//
// Design contract (§7 cross-process shared model): directory = in-process authoritative memory of
// the baseappmgr domain process; cross-process visibility = "the owner broadcasts deltas, consumers
// mirror locally + seq continuation" -- this file provides that model's protocol and the two sides'
// behavior pieces, with the transport byte surface injected (send function / on_datagram
// reception), containing no socket (UDP datagram mechanics belong to net/discovery, wired at the
// app layer).
//
//   - DirectoryPublisher, owner side: PlayerDirectory::Event -> incremental wire (monotonic seq) +
//     full snapshots (chunked SnapshotReply, periodic reconciliation/mismatch healing);
//   - DirectoryMirror, consumer side: read-only projection (eventual consistency, second-level) --
//     apply on contiguous seq / drop duplicates / stale + snapshot-request hook on gaps /
//     SnapshotReply chunk reassembly reset; query surface find/online_ids/size.
//
// Consistency statement (§5): the mirror = projection; arbitration and authoritative reads only on
// the manager -- reading a stale mirror costs at worst one failed call + re-resolve, it does not
// break the single writer.
//
// Wire format ("APD2" family, separate from the G-1 discovery surface "APD1" 32B fixed packets --
// directory delta/snapshot payloads exceed 32B, so a variable-length packet with fixed fields
// per-field little-endian encoded rather than memcpy of the struct body; gateway_addr is not on
// the wire -- the mirror is a locator surface, not a connection surface):
//   Common header 8B: magic u32 | version u16 | kind u8 | reserved u8
//   Delta (kind 1): seq u32 | event_kind u8 | reason u32 | player entry 69B
//   SnapshotRequest (kind 2): common header is the whole packet (8B -- requests carry no payload,
//   the reply goes out by broadcast)
//   SnapshotReply (kind 3): snapshot_id u32 | total_parts u16 | part_index u16 | baseline_seq u32 |
//     entry_count u16 | entry[entry_count] x 69B
//   Entry 69B: player_id u64 | anchor_epoch u64 | session_id u64 |
//     gateway_id u32 | zone_id u32 | state u8 | world_id u32 | map_id u64 |
//     instance_id u64 | space_id u64 | route_version u64
//
// Concurrency discipline: all Publisher/Mirror methods are driven single-threaded by the caller
// (same source as the discovery library); no internal threads, no clock dependency -- the pace is
// injected by the caller.

#include "apollo/game/session/player_directory.hpp"
#include "apollo/game/base/world_assignment.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

namespace apollo::game::session {

// ---- wire constants ----

inline constexpr std::uint32_t kDirectoryWireMagic = 0x41504432u;  // "APD2"
inline constexpr std::uint16_t kDirectoryWireVersion = 1;
inline constexpr std::size_t kDirectoryWireHeaderSize = 8;
inline constexpr std::size_t kDirectoryEntryWireSize = 69;

enum class DirectoryWireKind : std::uint8_t {
    Delta = 1,
    SnapshotRequest = 2,
    SnapshotReply = 3,
};

// Mirror entry = MirrorEntry (defined in player_directory.hpp -- common currency of the
// cross-process projection surface, shared by the directory mirror and full-report planes)

// ---- encode/decode (returns false = illegal/out-of-bounds payload, caller drops the packet) ----

// Delta entry region (event_kind + reason + 69B entry fields; shared by Delta and tests)
struct DirectoryDeltaBody {
    std::uint32_t seq = 0;  // owner monotonic seq (mirror continuation criterion)
    PlayerDirectory::Event::Kind event_kind = PlayerDirectory::Event::Kind::SessionUp;
    std::uint32_t reason = 0;
    MirrorEntry entry{};
};

[[nodiscard]] std::size_t encode_delta(const DirectoryDeltaBody& body,
                                       std::uint8_t* buf, std::size_t cap);
[[nodiscard]] bool decode_delta(const std::uint8_t* data, std::size_t len,
                                DirectoryDeltaBody& out);

[[nodiscard]] std::size_t encode_snapshot_request(std::uint8_t* buf,
                                                  std::size_t cap);
[[nodiscard]] bool is_snapshot_request(const std::uint8_t* data, std::size_t len);

struct DirectorySnapshotPart {
    std::uint32_t snapshot_id = 0;
    std::uint16_t total_parts = 1;
    std::uint16_t part_index = 0;  // starting from 0
    std::uint32_t baseline_seq = 0;
    std::vector<MirrorEntry> entries;
};

[[nodiscard]] std::size_t encode_snapshot_part(const DirectorySnapshotPart& part,
                                               std::uint8_t* buf, std::size_t cap);
[[nodiscard]] bool decode_snapshot_part(const std::uint8_t* data, std::size_t len,
                                        DirectorySnapshotPart& out);

// Max entries per part (~9KB datagram, safe margin within the UDP userspace budget)
inline constexpr std::size_t kMaxSnapshotPartEntries = 128;

// ---- DirectoryPublisher: owner-side publishing piece ----

class DirectoryPublisher {
public:
    // Send port injection (app layer hooks up UDP sendto; tests inject a capture stub). false =
    // send failure (the publishing piece does not retry -- UDP loss is healed by the snapshot
    // cycle; §2 event loss is not backstopped)
    using SendFn = std::function<bool(const std::uint8_t* data, std::size_t len)>;

    explicit DirectoryPublisher(SendFn send);

    // Directory event entry (app layer hooks up from PlayerDirectory::EventSink): seq increment +
    // Delta encode and send. player_id 0 events refuse to send (no zero player entries exist in the
    // directory).
    void publish(const PlayerDirectory::Event& event);

    // Full snapshot publish: chunked entries (each <= kMaxSnapshotPartEntries), consecutive parts,
    // new snapshot_id + baseline_seq = current seq (after mirror reassembly the snapshot is
    // authoritative for continuation). Returns the number of parts sent (an empty directory =
    // 1 empty snapshot part, likewise published).
    std::size_t publish_snapshot(const std::vector<MirrorEntry>& authoritative);

    [[nodiscard]] std::uint32_t seq() const noexcept {
        return seq_;
    }

private:
    SendFn send_;
    std::uint32_t seq_ = 0;      // Delta monotonic seq (mirror continuation criterion)
    std::uint32_t next_snapshot_id_ = 1;
};

// ---- DirectoryMirror: consumer-side read-only projection ----

class DirectoryMirror {
public:
    // Gap request hook (app layer hooks up SnapshotRequest sending; fired once on each entry to
    // the stale state -- repeated gaps do not re-request, a snapshot arrival resets it)
    using SnapshotRequester = std::function<void()>;

    // Receive port: decode + dispatch (Delta / SnapshotReply; SnapshotRequest is meaningless on
    // the consumer side, silently dropped). Illegal/truncated packets are dropped whole.
    void on_datagram(const std::uint8_t* data, std::size_t len);

    // Delta apply (internal path of on_datagram; directly drivable for tests/in-process reuse)
    void apply_delta(const DirectoryDeltaBody& body);

    // SnapshotReply chunk apply (same)
    void apply_snapshot_part(const DirectorySnapshotPart& part);

    void set_snapshot_requester(SnapshotRequester requester);

    // ---- query surface (§5 read-only projection) ----

    const MirrorEntry* find(std::uint64_t player_id) const;
    std::vector<std::uint64_t> online_ids() const;
    [[nodiscard]] std::size_t size() const noexcept {
        return entries_.size();
    }
    // Gap missing-snapshot state: true = seq gap awaiting a snapshot (the projection cannot be
    // trusted, the consumer guards itself -- routing failure goes re-resolve, §5 consistency
    // statement)
    [[nodiscard]] bool stale() const noexcept {
        return stale_;
    }
    [[nodiscard]] std::uint32_t last_seq() const noexcept {
        return last_seq_;
    }

private:
    void enter_stale();

    std::unordered_map<std::uint64_t, MirrorEntry> entries_;
    std::uint32_t last_seq_ = 0;      // max applied Delta seq
    bool has_seq_ = false;            // no Delta received yet
    bool stale_ = false;              // gap missing snapshot (awaiting snapshot reset)
    bool request_inflight_ = false;   // request sent this gap round (reset on arrival)
    SnapshotRequester requester_;
    // snapshot reassembly state (across packets: parts arrive strictly ascending by part_index,
    // a reorder or id change restarts)
    std::uint32_t assembling_snapshot_id_ = 0;
    std::uint16_t assembled_parts_ = 0;
    std::uint16_t next_part_index_ = 0;
    std::vector<MirrorEntry> assembled_entries_;
};

} // namespace apollo::game::session