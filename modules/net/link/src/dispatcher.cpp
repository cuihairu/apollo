// By-id dispatcher implementation (net M1 core, increment 2).

#include "apollo/net/link/dispatcher.hpp"

#include <exception>

namespace apollo::net::link {

DispatchResult Dispatcher::dispatch(std::uint16_t id, const std::uint8_t* data,
                                    std::size_t size) {
    if (table_ == nullptr) {
        // No route table installed = assembly incomplete: reject as an unknown
        // id (no guessing).
        ++stats_.unknown_id;
        return DispatchResult::kUnknownId;
    }
    const RouteEntry* entry = table_->find(id);
    if (entry == nullptr) {
        ++stats_.unknown_id;
        return DispatchResult::kUnknownId;
    }
    if (!allowed_.empty() && allowed_.find(entry->domain) == allowed_.end()) {
        ++stats_.domain_forbidden;
        return DispatchResult::kDomainForbidden;
    }
    const auto it = handlers_.find(id);
    if (it != handlers_.end() && it->second) {
        try {
            it->second(id, data, size);
        } catch (const std::exception&) {
            // Errors are data, not control flow (the correctness-core
            // discipline): a handler exception (bad JSON / truncated frame —
            // audit P1#11: the original bare handler call had no catch, so a
            // client's truncated frame could take down the process) must not
            // bubble up to the transport layer. The frame is counted as
            // rejected-by-exception and the statistics land with the caller
            // (the link receive path).
            ++stats_.handler_error;
            return DispatchResult::kHandlerError;
        }
        ++stats_.dispatched;
        return DispatchResult::kDispatched;
    }
    if (fallback_) {
        try {
            fallback_(id, data, size);
        } catch (const std::exception&) {
            ++stats_.handler_error;
            return DispatchResult::kHandlerError;
        }
    }
    ++stats_.no_handler;
    return DispatchResult::kNoHandler;
}

}  // namespace apollo::net::link
