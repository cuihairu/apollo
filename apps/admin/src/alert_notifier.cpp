#include "admin/alert_notifier.hpp"

#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <utility>

namespace apollo::admin {

namespace {

// Sample name at line start: up to `{` (labeled) or whitespace (bare sample);
// `#` comment lines do not take part in matching. Histogram family sections
// (from `# TYPE <name> histogram` up to the next TYPE) are skipped entirely --
// the suffix heuristic (_bucket/_sum/_count) would wrongly swallow ordinary
// metric names ending in _count, so it was dropped
bool type_declares_histogram(const std::string& line) {
    static const std::string kPrefix = "# TYPE ";
    if (line.rfind(kPrefix, 0) != 0) {
        return false;
    }
    const std::size_t name_begin = kPrefix.size();
    const std::size_t space = line.find(' ', name_begin);
    if (space == std::string::npos) {
        return false;
    }
    return line.compare(space + 1, std::string::npos, "histogram") == 0;
}

bool line_sample(const std::string& line, std::string& name, double& value) {
    if (line.empty() || line[0] == '#') {
        return false;
    }
    const std::size_t brace = line.find('{');
    const std::size_t space = line.find(' ');
    std::size_t name_end;
    if (brace != std::string::npos &&
        (space == std::string::npos || brace < space)) {
        name_end = brace;
    } else if (space != std::string::npos) {
        name_end = space;
    } else {
        return false;
    }
    name = line.substr(0, name_end);
    // Value = the last token after trailing whitespace on the line
    std::size_t end = line.size();
    while (end > 0 && (line[end - 1] == ' ' || line[end - 1] == '\r')) {
        --end;
    }
    std::size_t begin = end;
    while (begin > 0 && line[begin - 1] != ' ') {
        --begin;
    }
    if (begin == end) {
        return false;
    }
    const std::string token = line.substr(begin, end - begin);
    errno = 0;
    char* stop = nullptr;
    value = std::strtod(token.c_str(), &stop);
    return stop == token.c_str() + token.size() && !token.empty();
}

} // namespace

AlertNotifier::AlertNotifier(AlertNotifierConfig config)
    : config_(config) {}

void AlertNotifier::set_rules(std::vector<AlertRule> rules) {
    rules_ = std::move(rules);
    states_.clear();
}

void AlertNotifier::set_sink(Sink sink) {
    sink_ = std::move(sink);
}

void AlertNotifier::observe(const std::string& proc, const std::string& body,
                            std::uint64_t now_ms) {
    if (rules_.empty()) {
        return;
    }
    // Sample this tick's body line by line, then evaluate rule matches (a
    // rule's metric being absent = clear its state, do not keep a stale value)
    std::vector<double> observed(rules_.size(), 0.0);
    std::vector<bool> present(rules_.size(), false);
    std::size_t begin = 0;
    bool in_histogram = false;
    while (begin <= body.size()) {
        std::size_t end = body.find('\n', begin);
        if (end == std::string::npos) {
            end = body.size();
        }
        const std::string line = body.substr(begin, end - begin);
        if (type_declares_histogram(line)) {
            in_histogram = true;
        } else if (line.rfind("# TYPE ", 0) == 0) {
            in_histogram = false;
        } else if (!in_histogram) {
            std::string name;
            double value = 0.0;
            if (line_sample(line, name, value)) {
                for (std::size_t i = 0; i < rules_.size(); ++i) {
                    if (rules_[i].metric == name) {
                        observed[i] = value;
                        present[i] = true;
                    }
                }
            }
        }
        if (end == body.size()) {
            break;
        }
        begin = end + 1;
    }
    std::vector<ProcState>& per_rule = states_[proc];
    per_rule.resize(rules_.size());
    for (std::size_t i = 0; i < rules_.size(); ++i) {
        ProcState& state = per_rule[i];
        if (!present[i]) {
            state.breach = false;
            state.breach_start_ms = 0;
            continue;
        }
        const AlertRule& rule = rules_[i];
        state.last_value = observed[i];
        const bool over = rule.greater ? observed[i] > rule.threshold
                                       : observed[i] < rule.threshold;
        if (!over) {
            state.breach = false;
            state.breach_start_ms = 0;
            continue;
        }
        if (!state.breach) {
            state.breach = true;
            state.breach_start_ms = now_ms;
        }
        if (now_ms - state.breach_start_ms >= rule.sustain_ms) {
            try_fire(rule, state, proc, observed[i], now_ms);
        }
    }
}

void AlertNotifier::try_fire(const AlertRule& rule, ProcState& state,
                             const std::string& proc, double value,
                             std::uint64_t now_ms) {
    // (2) Silence window: fire-once, no refire inside the window (fired_once
    // is explicit -- last_fire_ms=0 is indistinguishable from "never fired",
    // and firing on the first tick at now_ms=0 is a legitimate point)
    if (state.fired_once &&
        now_ms - state.last_fire_ms < rule.silence_ms) {
        return;
    }
    // (3) Global rate cap (fixed window): window rollover is checked before
    // the cap -- a dropped fire does not update the silence window
    // (state.last_fire_ms), so the same breach may fire again after rollover
    if (!window_open_ ||
        now_ms - window_start_ms_ >= config_.rate_window_ms) {
        window_open_ = true;
        window_start_ms_ = now_ms;
        fired_in_window_ = 0;
    }
    if (fired_in_window_ >= config_.max_per_window) {
        ++dropped_;
        return;
    }
    state.fired_once = true;
    state.last_fire_ms = now_ms;
    ++fired_in_window_;
    ++fired_;
    AlertEvent event;
    event.rule_name = rule.name;
    event.proc = proc;
    event.metric = rule.metric;
    event.value = value;
    event.threshold = rule.threshold;
    event.greater = rule.greater;
    event.now_ms = now_ms;
    if (sink_) {
        try {
            sink_(event);
        } catch (...) {
            // Same three-prohibition rule as the observability surface:
            // swallow exceptions at the exit boundary, let none escape
        }
        return;
    }
    // Default exit: cat=alert structured line (local evidence trail, §5.2)
    std::cerr << alert_log_line(event) << std::endl;
}

// Proc liveness alert (apollo_proc_up<1, L8): the up state is fed in per tick
// by the hub's export-surface judgment (proc_states), sharing the same
// criteria; a separate ledger liveness_ (untouched by set_rules/observe) is
// used, while the silence/rate cap shares try_fire with the rule surface.
AlertRule proc_up_rule() {
    AlertRule rule;
    rule.name = "apollo_proc_up";
    rule.metric = "apollo_proc_up";
    rule.threshold = 1.0;
    rule.greater = false;  // < 1 = export-surface tombstone value (0)
    rule.sustain_ms = 0;   // The sustain window lives in the hub's stale
                           // criterion; down alone suffices to judge sustained
    return rule;           // silence uses the default 60s
}

void AlertNotifier::observe_liveness(const std::string& proc, bool up,
                                     std::uint64_t now_ms) {
    ProcState& state = liveness_[proc];
    if (up) {
        // Recovery clears the state (no stale value kept); fired_once and
        // last_fire_ms are preserved -- the silence-window contract matches
        // the rule surface (recovery does not clear silence)
        state.breach = false;
        state.breach_start_ms = 0;
        return;
    }
    if (!state.breach) {
        state.breach = true;
        state.breach_start_ms = now_ms;
    }
    // Fires on the first down tick (sustain=0); the value is always 0 = the
    // export-surface tombstone contract
    try_fire(proc_up_rule(), state, proc, 0.0, now_ms);
}

bool exposition_lookup(const std::string& body, const std::string& metric,
                       double& out) {
    std::size_t begin = 0;
    bool found = false;
    bool in_histogram = false;
    while (begin <= body.size()) {
        std::size_t end = body.find('\n', begin);
        if (end == std::string::npos) {
            end = body.size();
        }
        const std::string line = body.substr(begin, end - begin);
        if (type_declares_histogram(line)) {
            in_histogram = true;
        } else if (line.rfind("# TYPE ", 0) == 0) {
            in_histogram = false;
        } else if (!in_histogram) {
            std::string name;
            double value = 0.0;
            if (line_sample(line, name, value) && name == metric) {
                out = value;  // Take the last sample (multiple lines with the
                              // same name = distinguished by labels, which
                              // the rule surface does not resolve)
                found = true;
            }
        }
        if (end == body.size()) {
            break;
        }
        begin = end + 1;
    }
    return found;
}

std::vector<AlertRule> parse_alert_rules(const std::string& spec) {
    std::vector<AlertRule> rules;
    std::size_t begin = 0;
    while (begin <= spec.size()) {
        std::size_t end = spec.find(';', begin);
        if (end == std::string::npos) {
            end = spec.size();
        }
        const std::string item = spec.substr(begin, end - begin);
        begin = end + 1;
        if (item.empty()) {
            continue;
        }
        const std::size_t op = item.find_first_of("><");
        if (op == std::string::npos || op == 0 || op + 1 >= item.size()) {
            std::cerr << "alert rules: bad entry skipped: " << item
                      << std::endl;
            continue;
        }
        AlertRule rule;
        rule.metric = item.substr(0, op);
        rule.name = rule.metric;
        rule.greater = item[op] == '>';
        char* stop = nullptr;
        rule.threshold = std::strtod(item.c_str() + op + 1, &stop);
        if (stop != item.c_str() + item.size()) {
            std::cerr << "alert rules: bad threshold skipped: " << item
                      << std::endl;
            continue;
        }
        rules.push_back(std::move(rule));
    }
    return rules;
}

std::string alert_log_line(const AlertEvent& event) {
    std::ostringstream out;
    out << "alert rule=" << event.rule_name << " proc=" << event.proc
        << " metric=" << event.metric << " value=" << event.value
        << " threshold=" << event.threshold
        << " op=" << (event.greater ? ">" : "<")
        << " at_ms=" << event.now_ms;
    return out.str();
}

} // namespace apollo::admin
