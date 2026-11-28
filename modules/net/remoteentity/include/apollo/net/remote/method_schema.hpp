#pragma once
//
// RemoteMethodSchema — remote method schema (one of the remote-entity-call four-part set).
//
// Invokable method definition: method name/alias/invoke mode/target domain/
// argument types/timeout/idempotency.
// Design: docs/zh/architecture/remote-entity-call-design.md §5.2.
//

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "apollo/net/remote/entity_ref.hpp"

namespace apollo::net::remote {

enum class InvokeMode : std::int32_t {
    OneWay       = 0,
    RequestReply = 1,
    ReliableEvent = 2,
};

struct RemoteMethodSchema {
    std::string              method_name;
    std::string              method_alias;
    InvokeMode               mode          = InvokeMode::OneWay;
    EntityDomain             target_domain = EntityDomain::Anchor;
    std::vector<std::string> arg_types;
    std::chrono::milliseconds timeout{5000};
    bool                     idempotent = false;
};

}  // namespace apollo::net::remote
