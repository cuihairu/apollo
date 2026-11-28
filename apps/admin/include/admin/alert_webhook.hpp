#pragma once
//
// Alert webhook egress surface (logging.md §5.2 layer B send discipline,
// P3-3 leftover batch).
//
// Egress = RestTemplate (net-abstraction §5.10 curl facility) + default
// templates for four providers (JSON + one POST; (6) closed set of template
// variables -- the body is always the alert_log_line structured line, with no
// free expressions, closing off the injection surface). Of the six send-
// discipline items this surface covers:
//   (1) Backoff retries, at most 3 (default 5s/15s/60s, configurable for
//     millisecond-scale tests); if all still fail, fall back to the local log
//     (fallback, by default the cat=alert line) -- no alert is lost;
//   (4) Secrets ride env (APOLLO_WEBHOOK_URL/PROVIDER/SECRET), never into git
//     or the logs -- the failure path carries only the event (no URL/token);
//     DingTalk/Feishu signing (HMAC-SHA256 base64, OpenSSL as the single
//     crypto source §5.9);
//   (5) Outbound target whitelist: the target is the single URL given by env
//     at assembly time (hostOf extracts it into the RestTemplate whitelist,
//     closed at build time, no additions at run time -- same discipline as
//     §5.10 SSRF; the exporter does not open up arbitrary dialing either).
//   ((2)(3) silence/rate limiting live on the AlertNotifier decision surface;
//   (6) closed set shared with the notifier batch.)
//
// Threading contract: send() is a single-writer enqueue (called directly
// inside the serve tick, never blocks -- HTTP and retries happen on a private
// worker thread); the queue is bounded, and full means drop and count. The
// HTTP client exists only in the exporter process (an extension of the three
// prohibitions: game processes never fire webhooks directly).
//
// Surface boundary: the WeCom key / Slack URL is itself the credential (the
// token sits inside the env URL and never reaches the logs); DingTalk/Feishu
// signing secrets ride the secret env; on the provider code surface
// (errcode/code) an explicit nonzero means failure, any other 2xx counts as
// delivered (rate limits leave headroom under the §5.2 (3) rate cap).

#include "admin/alert_notifier.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace apollo::net::http {
class RestTemplate;
}

namespace apollo::admin {

struct AlertWebhookConfig {
    std::string provider = "slack";  // wecom|dingtalk|feishu|slack (unknown uses
                                     // the slack body)
    std::string url;                 // Target (includes the family token);
                                     // empty = surface disabled
    std::string secret;              // Signing key (for dingtalk/feishu);
                                     // empty = no signing
    std::uint32_t timeout_ms = 5000;
    std::uint32_t retry_delay_ms[3] = {5000, 15000, 60000};  // §5.2 ①
    std::size_t max_queue = 64;
};

/// Outbound worker (the send() enqueue surface is single-writer; retry,
/// signing, and POST run on the worker thread)
class AlertWebhook {
public:
    using Fallback = std::function<void(const AlertEvent&)>;
    using Clock = std::function<std::uint64_t()>;  // ms (injects the signing
                                                   // timestamp)

    explicit AlertWebhook(AlertWebhookConfig config);
    ~AlertWebhook();  // stop()

    AlertWebhook(const AlertWebhook&) = delete;
    AlertWebhook& operator=(const AlertWebhook&) = delete;

    /// Local write-back surface after retries are exhausted (by default the
    /// cat=alert line)
    void set_fallback(Fallback fallback);
    /// Inject the signing timestamp (by default system ms)
    void set_clock(Clock clock);

    void start();
    /// Drain the queue, then join the thread (stop during a retry immediately
    /// writes back via fallback and closes out)
    void stop();

    /// Sink surface (injected via AlertNotifier::set_sink): enqueue never
    /// blocks; full means drop and count
    void send(const AlertEvent& event);

    std::uint64_t delivered() const { return delivered_.load(); }
    std::uint64_t failed() const { return failed_.load(); }
    std::uint64_t dropped() const { return dropped_.load(); }
    std::uint64_t attempts() const { return attempts_.load(); }

private:
    void worker_loop();
    bool post_once(const AlertEvent& event);
    void attempt_with_retries(const AlertEvent& event);
    void run_fallback(const AlertEvent& event);
    /// Interruptible backoff (wakes on stop); returns false = already stopped
    bool wait_stoppable(std::uint32_t ms);

    AlertWebhookConfig config_;
    std::unique_ptr<apollo::net::http::RestTemplate> client_;  // Whitelist closed at build time
    Fallback fallback_;
    Clock clock_;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<AlertEvent> queue_;
    bool stopping_ = false;  // Guarded by mutex_
    std::atomic<std::uint64_t> delivered_{0};
    std::atomic<std::uint64_t> failed_{0};
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> attempts_{0};
};

/// Default-template rendering for the four providers (JSON + one POST; the
/// body is the alert_log_line closed set).
/// Unknown providers use the slack shape ({"text":...}).
std::string render_webhook_body(const std::string& provider,
                                const AlertEvent& event);

/// Signed URL (DingTalk: timestamp=ms + urlencode(sign); Feishu: timestamp=s +
/// raw base64 sign; WeCom/Slack/empty secret returned unchanged -- the family
/// has no signing)
std::string signed_webhook_url(const std::string& provider, const std::string& url,
                               const std::string& secret, std::uint64_t now_ms);

/// env assembly surface: APOLLO_WEBHOOK_URL / APOLLO_WEBHOOK_PROVIDER /
/// APOLLO_WEBHOOK_SECRET (provider normalized to lowercase; empty url =
/// surface disabled)
AlertWebhookConfig parse_webhook_config();

} // namespace apollo::admin
