#pragma once

#include <cstdint>
#include <string>

namespace gateway {

// This process's M1 handshake identity (the self_name of every active/passive
// Link in this gateway carries the same value). When multiple gateways share a
// plane, the peer passive side keys peers by the dialer's self_name
// (link_manager disambiguates by name) -- each gateway must dial in with a
// process-unique identity; duplicate ids evict each other (D10 case 1 measured:
// the second gateway took over the first gateway's peer slot, causing its
// admission RPCs to fail). An unconfigured gateway_id (0) = single-gateway/test
// default, falling back to the legacy value "gateway" (keeps existing wiring
// and tests compatible).
inline std::string gateway_self_name(std::uint32_t gateway_id) {
    if (gateway_id == 0) {
        return std::string("gateway");
    }
    return "gateway-" + std::to_string(gateway_id);
}

// Session/request id base (multi-gateway identity domain): the in-process
// monotonic counter starts at this base. A single gateway (gateway_id 0) uses
// base 1 (legacy numbering compatibility); multiple gateways derive a high-bit
// domain from gateway_id to carry process identity -- session/request ids are
// unique across gateways (two gateways both numbering from 1 would collide in
// the World session table / request correlation keys, breaking the "each of
// two sessions stays valid without overwriting the other" rule). The return
// value is always nonzero (0 is the unconfigured sentinel); gateway_id occupies
// the high 32 bits and the in-process counter the low 32 bits (4e9 sessions per
// gateway is plenty).
inline std::uint64_t gateway_id_base(std::uint32_t gateway_id) {
    if (gateway_id == 0) {
        return 1;
    }
    return (static_cast<std::uint64_t>(gateway_id) << 32) | 1u;
}

} // namespace gateway
