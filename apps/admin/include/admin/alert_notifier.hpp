#pragma once
//
// Alert notifier minimal surface (logging.md §5.2 layer B kernel, P3-3
// leftover batch).
//
// Division of labor: layer A (the standard Alertmanager stack) has zero code
// here; layer B = this surface -- rule table + evaluation + silence
// aggregation + rate cap + event egress. Egress v1 = injected sink, with the
// cat=alert structured line falling back to the local log (§5.2: "the alert
// event itself lands in the local log as a structured line as usual");
// webhook POST + four-provider templates have shipped with the §5.10 curl
// egress batch (alert_webhook.hpp).
//
// Send discipline (this surface covers four of the §5.2 six items):
//   (2) Same-rule silence-window aggregation: fire only after sustain_ms
//     continuous breach across ticks (0 = fire on the first tick), plus
//     fire-once and silence_ms silence (default 60s);
//   (3) Global rate cap: 10/min by default (fixed window), over the cap means
//     drop and count (no backlog, no replay; a dropped fire does not update
//     the silence window -- it may fire again after window rollover);
//   (5) Outbound target whitelist: v1 has no outbound target; the injected
//     sink surface is the whitelist boundary (the target is supplied by the
//     assembler, no additions at run time);
//   (6) Closed set of template variables: AlertEvent fields are fixed, and
//     the template-rendering surface lives in the webhook batch
//     (render_webhook_body, whose body is always alert_log_line).
//   ((1) backoff retry / (4) secret management shipped with the webhook egress
//   batch.)
//
// Decision surface: observe(proc, body, now) extracts `<name> <value>` from
// each exposition line and matches against the rules -- `# TYPE` comment lines
// are skipped; a whole histogram family section (from `# TYPE <name>
// histogram` up to the next TYPE) takes no part in matching; a rule's metric
// being absent from this tick's body means no observation for that rule this
// tick (clear its state, do not keep a stale value). State is accounted
// independently per rule x proc, with no cross-process leakage. The proc
// liveness alert (apollo_proc_up<1) is built in (observe_liveness): proc_up is
// synthesized on the hub's egress surface and is not part of the pushed body;
// the up state is fed in per tick through the same criteria of
// MetricsHub::proc_states and accounted separately (set_rules/observe do not
// touch it); silence/rate cap shares the same machinery with the rule surface
// (try_fire).
//
// Threading contract: observe/observe_liveness are single-writer (called
// directly at the 931 intake point and liveness sweep inside the serve-loop
// pump tick), with no locking.

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace apollo::admin {

/// Rule-table entry (metric threshold evaluation + silence window)
struct AlertRule {
    std::string name;      // Rule name (event identifier; env-derived rule =
                           // metric name)
    std::string metric;    // Exposition sample name (bare counter/gauge)
    double threshold = 0.0;
    bool greater = true;   // true: fires when value > threshold; false: when
                           // value < threshold
    std::uint64_t sustain_ms = 0;      // Sustained-breach window across ticks
                                       // (0 = fire on the first tick)
    std::uint64_t silence_ms = 60000;  // Post-fire silence window (same
                                       // rule x proc)
};

/// Event (closed set of template variables -- (6))
struct AlertEvent {
    std::string rule_name;
    std::string proc;
    std::string metric;
    double value = 0.0;
    double threshold = 0.0;
    bool greater = true;
    std::uint64_t now_ms = 0;
};

struct AlertNotifierConfig {
    std::uint64_t rate_window_ms = 60000;
    std::uint32_t max_per_window = 10;  // §5.2 (3), default 10/min
};

/// Evaluation + aggregation + rate limiting + egress (rule table injected;
/// egress sink injected)
class AlertNotifier {
public:
    using Sink = std::function<void(const AlertEvent&)>;

    explicit AlertNotifier(AlertNotifierConfig config = {});

    /// Replace the whole table (supplied once by the assembler; no run-time
    /// changes -- the same stance as the (5) whitelist)
    void set_rules(std::vector<AlertRule> rules);
    /// Inject egress; unset = the default cat=alert structured line (local
    /// evidence trail)
    void set_sink(Sink sink);

    /// Per-tick intake: evaluate a proc's pushed body (exposition text)
    /// against the rule table and keep account
    void observe(const std::string& proc, const std::string& body,
                 std::uint64_t now_ms);

    /// Proc liveness alert (apollo_proc_up<1; the built-in rule takes no slot
    /// in the rule table): the up state comes from the hub's egress-surface
    /// criteria (MetricsHub::proc_states), fed in per tick by the serve pump.
    /// Fires on the first down tick (the staleness criterion is itself the
    /// sustain window, sustain=0); recovery clears the state; sustained down
    /// refires per the silence window; silence/rate cap shared with the rule
    /// surface.
    void observe_liveness(const std::string& proc, bool up,
                          std::uint64_t now_ms);

    std::uint64_t fired() const { return fired_; }
    std::uint64_t dropped() const { return dropped_; }
    std::size_t rule_count() const { return rules_.size(); }

private:
    struct ProcState {
        bool breach = false;             // Whether the previous tick was over
                                         // the threshold
        bool fired_once = false;         // Explicit "never fired" (can fire at
                                         // time 0)
        std::uint64_t breach_start_ms = 0;
        std::uint64_t last_fire_ms = 0;
        double last_value = 0.0;
    };

    void try_fire(const AlertRule& rule, ProcState& state,
                  const std::string& proc, double value, std::uint64_t now_ms);

    AlertNotifierConfig config_;
    std::vector<AlertRule> rules_;
    Sink sink_;  // Empty = default line egress
    // proc -> per-rule state (indices aligned with rules_); observe is
    // single-writer, so no lock
    std::unordered_map<std::string, std::vector<ProcState>> states_;
    // Separate ledger for the proc liveness alert (key = proc) --
    // set_rules/observe do not touch it, the two state paths do not cross
    std::unordered_map<std::string, ProcState> liveness_;
    bool window_open_ = false;  // Rate window opened (distinguishable from
                                // "not opened" at now_ms=0)
    std::uint64_t window_start_ms_ = 0;
    std::uint32_t fired_in_window_ = 0;
    std::uint64_t fired_ = 0;
    std::uint64_t dropped_ = 0;
};

/// Single-metric lookup in an exposition body (line form `<name>{labels}
/// value`; take the last sample value of the rule-matched name). Returns true
/// on a hit. Shared by tests and the notifier.
bool exposition_lookup(const std::string& body, const std::string& metric,
                       double& out);

/// env rule surface (minimal): APOLLO_ALERT_RULES = `<metric><op><threshold>`
/// entries joined by `;`, with op in {>, <} (e.g.
/// "gateway_sessions<1;world_queue_depth>100").
/// Rule name = metric name; sustain/silence take the defaults. Bad entries are
/// skipped without aborting.
std::vector<AlertRule> parse_alert_rules(const std::string& spec);

/// Built-in rule for the proc liveness alert (for observe_liveness only):
/// metric = the name of the liveness gauge synthesized on the hub's egress
/// surface; threshold 1 / less -- the egress-surface tombstone value 0 < 1
/// means down; sustain=0 (the staleness criterion is itself the sustain
/// window), silence uses the default 60s.
AlertRule proc_up_rule();

/// Default line-egress text (the msg segment of the cat=alert structured
/// line; tests may compare it byte for byte)
std::string alert_log_line(const AlertEvent& event);

} // namespace apollo::admin
