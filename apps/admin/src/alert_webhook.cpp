#include "admin/alert_webhook.hpp"

#include "apollo/net/http/rest_client.h"

#include <nlohmann/json.hpp>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <utility>

namespace apollo::admin {

namespace {

using apollo::net::http::HttpResponse;
using apollo::net::http::RestTemplate;
using apollo::net::http::RestTemplateBuilder;

// ---- Signing primitives (OpenSSL as the single crypto source, §5.9) ----

std::string hmac_sha256_base64(const std::string& key, const std::string& data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
         reinterpret_cast<const unsigned char*>(data.data()), data.size(), md,
         &md_len);
    unsigned char b64[EVP_MAX_MD_SIZE * 2] = {0};
    const int n = EVP_EncodeBlock(b64, md, static_cast<int>(md_len));
    return std::string(reinterpret_cast<char*>(b64), static_cast<std::size_t>(n));
}

std::string provider_lower(const std::string& provider) {
    std::string out = provider;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string append_query(const std::string& url, const std::string& query) {
    return url + (url.find('?') == std::string::npos ? '?' : '&') + query;
}

// Provider code surface: an explicit nonzero errcode/code means failure
// (rate limit / bad credentials); absent fields count as delivered
bool body_code_ok(const std::string& body) {
    try {
        const auto parsed = nlohmann::json::parse(body);
        if (parsed.is_object()) {
            if (parsed.contains("errcode") && parsed["errcode"].is_number_integer() &&
                parsed["errcode"].get<long long>() != 0) {
                return false;
            }
            if (parsed.contains("code") && parsed["code"].is_number_integer() &&
                parsed["code"].get<long long>() != 0) {
                return false;
            }
        }
    } catch (...) {
        // Non-JSON body: a gateway relay outside the provider family -- accept
        // it under the 2xx-delivered contract
    }
    return true;
}

std::uint64_t system_now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

} // namespace

// ---- AlertWebhook ----

AlertWebhook::AlertWebhook(AlertWebhookConfig config) : config_(std::move(config)) {
    // (5) Whitelist: the target is the host of the single URL fixed at
    // assembly time, closed at build time (same discipline as §5.10 SSRF; an
    // empty hostOf = an empty table = reject everything -- fail closed)
    client_ = std::make_unique<RestTemplate>(
        RestTemplateBuilder()
            .allowHost(RestTemplate::hostOf(config_.url))
            .timeout(config_.timeout_ms)
            .build());
    clock_ = system_now_ms;
}

AlertWebhook::~AlertWebhook() {
    stop();
}

void AlertWebhook::set_fallback(Fallback fallback) {
    fallback_ = std::move(fallback);
}

void AlertWebhook::set_clock(Clock clock) {
    clock_ = std::move(clock);
}

void AlertWebhook::start() {
    if (worker_.joinable()) {
        return;
    }
    worker_ = std::thread([this] { worker_loop(); });
}

void AlertWebhook::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void AlertWebhook::send(const AlertEvent& event) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= config_.max_queue) {
            ++dropped_;  // (3) Backstop tier leaving headroom for rate limits:
                         // drop when full instead of piling up
            return;
        }
        queue_.push_back(event);
    }
    cv_.notify_one();
}

bool AlertWebhook::wait_stoppable(std::uint32_t ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return !cv_.wait_for(lock, std::chrono::milliseconds(ms),
                         [this] { return stopping_; });
}

void AlertWebhook::worker_loop() {
    for (;;) {
        AlertEvent event;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                return;  // stopping_ and the queue is drained
            }
            event = std::move(queue_.front());
            queue_.pop_front();
        }
        attempt_with_retries(event);
    }
}

bool AlertWebhook::post_once(const AlertEvent& event) {
    ++attempts_;
    const std::uint64_t now = clock_ ? clock_() : 0;
    const std::string url =
        signed_webhook_url(config_.provider, config_.url, config_.secret, now);
    const HttpResponse resp =
        client_->postForJson(url, render_webhook_body(config_.provider, event));
    if (resp.statusCode / 100 != 2) {
        return false;
    }
    return body_code_ok(resp.body);
}

void AlertWebhook::attempt_with_retries(const AlertEvent& event) {
    for (int attempt = 0; attempt <= 3; ++attempt) {  // First send + at most 3
                                                     // retries (§5.2 (1))
        if (attempt > 0) {
            if (!wait_stoppable(config_.retry_delay_ms[attempt - 1])) {
                ++failed_;
                run_fallback(event);  // Stopping: skip retries but keep the
                                      // evidence trail
                return;
            }
        }
        if (post_once(event)) {
            ++delivered_;
            return;
        }
    }
    ++failed_;
    run_fallback(event);
}

void AlertWebhook::run_fallback(const AlertEvent& event) {
    if (fallback_) {
        try {
            fallback_(event);  // Same three-prohibition rule as the
                               // observability surface: swallow exceptions at
                               // the exit boundary
        } catch (...) {
        }
        return;
    }
    std::cerr << alert_log_line(event) << std::endl;
}

// ---- Pure-function surface ----

std::string render_webhook_body(const std::string& provider,
                                const AlertEvent& event) {
    // (6) Template-variable closed set: the body is always alert_log_line
    // (the structured line); the envelope follows the provider family
    const std::string line = alert_log_line(event);
    nlohmann::json body;
    if (provider == "wecom") {
        body["msgtype"] = "markdown";
        body["markdown"]["content"] = line;
    } else if (provider == "dingtalk") {
        body["msgtype"] = "markdown";
        body["markdown"]["title"] = "alert";
        body["markdown"]["text"] = line;
    } else if (provider == "feishu") {
        body["msg_type"] = "text";
        body["content"]["text"] = line;
    } else {  // Slack and unknown families: a generic text body
        body["text"] = line;
    }
    return body.dump();
}

std::string signed_webhook_url(const std::string& provider, const std::string& url,
                               const std::string& secret, std::uint64_t now_ms) {
    if (secret.empty()) {
        return url;
    }
    if (provider == "dingtalk") {
        // sign = base64(HMAC-SHA256(secret, "<ts>\n<ts>")), with ts in
        // milliseconds; the signature needs URL encoding in the query (base64
        // contains +/=)
        const std::string ts = std::to_string(now_ms);
        const std::string sign =
            hmac_sha256_base64(secret, ts + "\n" + ts);
        return append_query(url, "timestamp=" + ts + "&sign=" +
                                     RestTemplate::encodeParam(sign));
    }
    if (provider == "feishu") {
        // ts is in seconds; sign is raw base64 (provider documentation
        // contract)
        const std::string ts = std::to_string(now_ms / 1000);
        const std::string sign = hmac_sha256_base64(secret, ts + "\n" + ts);
        return append_query(url, "timestamp=" + ts + "&sign=" + sign);
    }
    return url;  // WeCom key / Slack URL is itself the credential -- the
                 // family has no signing
}

AlertWebhookConfig parse_webhook_config() {
    AlertWebhookConfig config;
    if (const char* url = std::getenv("APOLLO_WEBHOOK_URL")) {
        config.url = url;
    }
    if (const char* provider = std::getenv("APOLLO_WEBHOOK_PROVIDER")) {
        config.provider = provider_lower(provider);
    }
    if (const char* secret = std::getenv("APOLLO_WEBHOOK_SECRET")) {
        config.secret = secret;
    }
    return config;
}

} // namespace apollo::admin
