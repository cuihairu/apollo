#pragma once

#include "apollo/core/log/appender.h"
#include "apollo/core/log/structured.h"

#include <functional>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Push-outlet appender (L4: the second outlet of logging.md §5's
 * dual-outlet design)
 *
 * append runs on the logger's calling thread (reachable from any thread) — it
 * formats the line and hands it to the injected transport sink. This class
 * knows nothing about networking, does no buffering and never blocks:
 * disconnected-degradation terms (bounded queue + drop-newest when full +
 * redelivery on reconnect) belong to the transport sink; collection is never
 * a runtime dependency.
 */
class PushAppender : public IAppender {
public:
    using Sink = std::function<void(const std::string& structured_line)>;

    explicit PushAppender(Sink sink) : sink_(std::move(sink)) {}

    void append(const LogRecord& record) override {
        if (!sink_) {
            return;
        }
        try {
            sink_(to_structured_line(record));
        } catch (...) {
            // sink exception = collector-surface failure: swallow it — the
            // local file remains the source of truth
        }
    }

    void flush() override {}

private:
    Sink sink_;
};

} // namespace log
} // namespace core
} // namespace apollo
