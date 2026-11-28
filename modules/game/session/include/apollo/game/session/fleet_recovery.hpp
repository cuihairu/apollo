#pragma once

// Cross-process recovery phase (G-1 closeout batch increment ③; the G-1 plane skeleton for the
// session-and-online-directory §6 manager row + net-abstraction §7 recovery-phase exclusivity).
//
// Design contract (§6 crash recovery = full-report rebuild): manager dies -> machined restarts it ->
// recovery-phase exclusivity (reject new admissions until converged) -> each Zone/gateway **fully
// re-reports** its live sessions -> convergence opens admissions. The directory has no journal (a
// volatile index, rebuild < 1s @ 5000 entries). This file provides three pieces of that plane:
//
//   - FullReport wire ("APD2" family kind=4, same magic as the increment-② directory mirror surface,
//     split by kind; multi-part follows the same SnapshotReply discipline);
//   - FleetReporter, the reporting side (Zone/gateway): local live sessions -> consecutive FullReport
//     parts (injected SendFn, same as DirectoryPublisher, no socket);
//   - FleetRecoveryCoordinator on the manager side: recovery-phase state machine (Normal <->
//     Recovering), part reassembly + convergence decision (all registered reporters have reported
//     **or** timeout opens -- the recovery phase does not hold admissions indefinitely, the skeleton
//     backstop of §6 "exclusive until converged").
//
// intake semantics (restore-not-kick, §6): the reporter rebuilds the directory from live sessions --
// existing entries keep their epoch and refresh the binding column, missing entries are written via
// session_up, and it **never emits Kicked** (no eviction during recovery). Concrete landing is
// PlayerDirectory::intake_full_report (wired by the app layer via the ReportIntake callback).
//
// Scope note: this increment covers only the §6 manager row (recovery-phase exclusivity + full
// re-report + convergence opening); window handling for the Zone/gateway death row
// (mark_suspended) needs the roster's zone column and a tick driver, left to a later batch.
//
// Wire format (FullReport, kind=4): common 8B header (same as APD2) + component_id u64 |
// zone_id u32 | report_id u32 | total_parts u16 | part_index u16 | entry_count u16 |
// entry[entry_count] x 69B (entry format same as the mirror surface -- 69B projected entry; the
// reporter has no epoch concept, the epoch column is always 0, arbitration key belongs to manager).
//
// Concurrency discipline: single-threaded driver, caller-fed clock (now_ms), same source as
// discovery/mirror surfaces.

#include "apollo/game/session/directory_mirror.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace apollo::game::session {

// ---- wire constants (FullReport, kind=4) ----

inline constexpr std::uint8_t kDirectoryWireKindFleetReport = 4;
// FullReport part header (component_id + zone_id + report_id + total_parts +
// part_index + entry_count)
inline constexpr std::size_t kFleetReportPartHeaderSize = 30;

struct FleetReportPart {
    std::uint64_t component_id = 0;  // reporter component number (0 = invalid, drop the whole packet)
    std::uint32_t zone_id = 0;       // reporter's host domain (0 = ungrouped)
    std::uint32_t report_id = 0;     // report round (same round, same id; id change = new round)
    std::uint16_t total_parts = 1;
    std::uint16_t part_index = 0;    // starting from 0
    std::vector<MirrorEntry> entries;
};

[[nodiscard]] std::size_t encode_fleet_report(const FleetReportPart& part,
                                              std::uint8_t* buf, std::size_t cap);
[[nodiscard]] bool decode_fleet_report(const std::uint8_t* data, std::size_t len,
                                       FleetReportPart& out);
// kind discrimination (route before decode -- for management-side packet demultiplexing)
[[nodiscard]] bool is_fleet_report(const std::uint8_t* data, std::size_t len);

// ---- FleetReporter: reporting side (Zone/gateway) ----

class FleetReporter {
public:
    // Send port injection (same as DirectoryPublisher::SendFn; app layer hooks up UDP sendto)
    using SendFn = std::function<bool(const std::uint8_t* data, std::size_t len)>;

    FleetReporter(std::uint64_t component_id, std::uint32_t zone_id, SendFn send);

    // Full re-report: consecutive parts for live sessions (each <= kMaxSnapshotPartEntries). Returns
    // the number of parts sent (empty table = 1 empty part -- manager-side intake of an empty set
    // means no sessions survived). component_id 0 refuses to send (invalid on the wire).
    std::size_t report_full(const std::vector<MirrorEntry>& sessions);

    [[nodiscard]] std::uint64_t component_id() const noexcept {
        return component_id_;
    }

private:
    std::uint64_t component_id_;
    std::uint32_t zone_id_;
    SendFn send_;
    std::uint32_t next_report_id_ = 1;
};

// ---- FleetRecoveryCoordinator: manager-side recovery phase ----

class FleetRecoveryCoordinator {
public:
    enum class Phase : std::uint8_t {
        Normal = 0,    // converged and open (admissions allowed)
        Recovering,    // recovery-phase exclusivity (new admissions rejected, awaiting full reports)
    };

    // Full-report intake callback (app layer hooks up PlayerDirectory::intake_full_report;
    // component/zone passed through for logging and routing)
    using ReportIntake = std::function<void(
        std::uint64_t component_id, std::uint32_t zone_id,
        const std::vector<MirrorEntry>& sessions)>;

    // expected_reporters = number of registered reporters (convergence criterion ①; 0 = no
    // registered reporters -- the recovery phase opens via timeout); timeout_ms = convergence
    // criterion ② (open immediately on timeout since begin, recovery phase does not hold
    // admissions indefinitely)
    FleetRecoveryCoordinator(std::size_t expected_reporters, std::uint32_t timeout_ms,
                             ReportIntake intake);

    // Enter the recovery phase (idempotent: only Normal -> Recovering; already Recovering does
    // nothing -- repeated begin does not drift the deadline). Called on manager restart (the
    // startup sequence after machined restarts it).
    void begin(std::uint64_t now_ms);

    // FullReport part reception (decode guards live in decode_fleet_report; here only reassembly
    // discipline: strictly ascending part_index per component, a changed report_id restarts, a
    // non-initial part has nothing to attach to and is dropped). Complete reception -> intake
    // callback + record in the reported set. Returns false = out-of-order/invalid, dropped.
    bool on_report_part(const FleetReportPart& part);

    // Clock feed + convergence decision: reported count >= registered count **or** timeout -> Normal
    // (converged and open)
    void tick(std::uint64_t now_ms);

    // Admission gate query (recovery-phase exclusivity -- app layer hooks up bindSession/assignWorld
    // to reject new admissions)
    [[nodiscard]] bool admissible() const noexcept {
        return phase_ == Phase::Normal;
    }
    [[nodiscard]] bool recovering() const noexcept {
        return phase_ == Phase::Recovering;
    }
    [[nodiscard]] Phase phase() const noexcept {
        return phase_;
    }
    [[nodiscard]] std::size_t reported_count() const noexcept {
        return reported_.size();
    }
    // Number of reporters at the most recent convergence (convergence clears reported_; this
    // reading is for the observation surface)
    [[nodiscard]] std::size_t last_reported_count() const noexcept {
        return last_reported_;
    }

private:
    void converge();

    struct Reassembly {
        std::uint32_t report_id = 0;
        std::uint16_t total_parts = 0;
        std::uint16_t next_part_index = 0;
        std::vector<MirrorEntry> entries;
    };

    std::size_t expected_reporters_;
    std::uint32_t timeout_ms_;
    ReportIntake intake_;
    Phase phase_ = Phase::Normal;
    std::uint64_t begun_at_ms_ = 0;
    std::size_t last_reported_ = 0;
    std::unordered_map<std::uint64_t, Reassembly> reassembly_;
    std::unordered_set<std::uint64_t> reported_;
};

} // namespace apollo::game::session