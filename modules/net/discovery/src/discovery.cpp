#include "apollo/net/discovery/discovery.hpp"

#include <algorithm>

namespace apollo::net::discovery {

namespace {

// Fixed-width little-endian read/write primitives (wire order = little-endian;
// x86/ARM hosts map directly; per-field encoding keeps endianness explicit)
void put_u16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}

void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

void put_u64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

std::uint16_t get_u16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint32_t get_u32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
    }
    return v;
}

std::uint64_t get_u64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

} // namespace

// ---- WirePacket: fixed-width encoding (see header comments for the offset table) ----

void WirePacket::encode_to(std::uint8_t (&buf)[kWireSize]) const noexcept {
    std::memset(buf, 0, kWireSize);
    put_u32(buf + 0, magic);
    put_u16(buf + 4, version);
    buf[6] = static_cast<std::uint8_t>(op);
    buf[7] = reserved0;
    put_u64(buf + 8, component_id);
    put_u32(buf + 16, zone_id);
    put_u16(buf + 20, service_port);
    std::memcpy(buf + 22, reserved1, 3);
    put_u32(buf + 25, seq);
    // 29..31 stay zero from memset (trailing reserved)
}

bool WirePacket::decode_from(const std::uint8_t (&buf)[kWireSize],
                             WirePacket& out) noexcept {
    if (get_u32(buf + 0) != kWireMagic || get_u16(buf + 4) != kWireVersion) {
        return false;  // Magic/version mismatch: drop whole packet (no version negotiation in skeleton phase -- single version)
    }
    out.magic = kWireMagic;
    out.version = kWireVersion;
    const auto raw_op = buf[6];
    if (raw_op != static_cast<std::uint8_t>(Op::Register) &&
        raw_op != static_cast<std::uint8_t>(Op::Heartbeat) &&
        raw_op != static_cast<std::uint8_t>(Op::Deregister) &&
        raw_op != static_cast<std::uint8_t>(Op::Query) &&
        raw_op != static_cast<std::uint8_t>(Op::Advertise) &&
        raw_op != static_cast<std::uint8_t>(Op::DeathSubscribe) &&
        raw_op != static_cast<std::uint8_t>(Op::DeathNotify)) {
        return false;  // Unknown op: drop
    }
    out.op = static_cast<Op>(raw_op);
    out.reserved0 = buf[7];
    out.component_id = get_u64(buf + 8);
    out.zone_id = get_u32(buf + 16);
    out.service_port = get_u16(buf + 20);
    std::memcpy(out.reserved1, buf + 22, 3);
    out.seq = get_u32(buf + 25);
    return true;
}

// ---- DiscoveryBeacon ----

DiscoveryBeacon::DiscoveryBeacon(MemberId self, std::string directory_host,
                                 std::uint16_t directory_port,
                                 BeaconTransport& transport,
                                 std::uint32_t interval_ms)
    : self_(self)
    , directory_host_(std::move(directory_host))
    , directory_port_(directory_port)
    , transport_(&transport)
    , interval_ms_(interval_ms) {
}

bool DiscoveryBeacon::register_self() {
    return send(Op::Register);
}

bool DiscoveryBeacon::beat() {
    ++seq_;
    return send(Op::Heartbeat);
}

bool DiscoveryBeacon::deregister() {
    return send(Op::Deregister);
}

bool DiscoveryBeacon::send(Op op) {
    if (!self_.is_valid() || transport_ == nullptr) {
        return false;
    }
    WirePacket p;
    p.op = op;
    p.component_id = self_.component_id;
    p.zone_id = self_.zone_id;
    p.service_port = self_.service_port;
    p.seq = seq_;
    std::uint8_t buf[kWireSize];
    p.encode_to(buf);
    return transport_->send_to(directory_host_, directory_port_, buf);
}

// ---- FleetMember ----

FleetMember::FleetMember(MemberId self, std::string directory_host,
                         std::uint16_t directory_port,
                         BeaconTransport& transport,
                         std::uint32_t interval_ms)
    : beacon_(self, std::move(directory_host), directory_port, transport,
              interval_ms)
    , directory_port_(directory_port)
    , interval_ms_(interval_ms) {
}

void FleetMember::tick(std::uint64_t now_ms) {
    if (stopped_ || !beacon_.self().is_valid() || directory_port_ == 0) {
        return;
    }
    if (sent_once_ && now_ms - last_sent_ms_ < interval_ms_) {
        return;
    }
    if (beacon_.beat()) {
        sent_once_ = true;
        on_wire_ = true;
        last_sent_ms_ = now_ms;
    }
}

void FleetMember::stop() {
    if (stopped_ || !sent_once_) {
        return;
    }
    if (beacon_.deregister()) {
        on_wire_ = false;
        stopped_ = true;
    }
}

// ---- DiscoveryRegistry ----

DiscoveryRegistry::DiscoveryRegistry(std::uint32_t heartbeat_interval_ms)
    : interval_ms_(heartbeat_interval_ms) {
}

bool DiscoveryRegistry::on_packet(const std::uint8_t (&buf)[kWireSize],
                                  std::uint64_t now_ms) {
    WirePacket p;
    if (!WirePacket::decode_from(buf, p)) {
        return false;
    }
    MemberId m;
    m.component_id = p.component_id;
    m.zone_id = p.zone_id;
    m.service_port = p.service_port;
    m.seq = p.seq;
    if (!m.is_valid()) {
        return false;  // Zero component id is illegal (fleet identity invariant)
    }
    if (p.op == Op::Query || p.op == Op::Advertise || p.op == Op::DeathSubscribe ||
        p.op == Op::DeathNotify) {
        return false;  // Discovery/death-plane ops do not enter the member plane (machined routing layer splits them)
    }

    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [&](const RegistryEntry& e) {
                               return e.member.component_id == m.component_id;
                           });

    if (p.op == Op::Deregister) {
        if (it != entries_.end()) {
            entries_.erase(it);  // Graceful deregistration goes offline directly (not queued as a
                                 // death -- deliberate action is semantically distinct from abnormal
                                 // death; the mgr consumer only sees abnormal deaths)
        }
        return true;
    }

    if (it != entries_.end()) {
        it->member = m;        // Repeated register/heartbeat = refresh (idempotent; service port may change)
        it->last_seen_ms = now_ms;
    } else {
        entries_.push_back(RegistryEntry{m, now_ms});
    }
    return true;
}

void DiscoveryRegistry::expire(std::uint64_t now_ms) {
    const std::uint64_t ttl = ttl_ms();
    std::vector<RegistryEntry> alive;
    alive.reserve(entries_.size());
    for (auto& e : entries_) {
        if (now_ms - e.last_seen_ms > ttl) {
            deaths_.push_back(e.member);  // Timeout death queued (mgr consumer pulls)
        } else {
            alive.push_back(e);
        }
    }
    entries_ = std::move(alive);
}

std::vector<RegistryEntry> DiscoveryRegistry::members() const {
    return entries_;
}

std::size_t DiscoveryRegistry::member_count() const noexcept {
    return entries_.size();
}

std::uint32_t DiscoveryRegistry::ttl_ms() const noexcept {
    return interval_ms_ * kDeathTtlFactor;
}

std::vector<MemberId> DiscoveryRegistry::drain_deaths() {
    auto out = std::move(deaths_);
    deaths_.clear();
    return out;
}

// ---- Cross-process death-event reporting (increment (1)) ----

bool death_event_from(const WirePacket& packet, DeathEvent& out) {
    if (packet.op != Op::DeathNotify) {
        return false;
    }
    MemberId m;
    m.component_id = packet.component_id;
    m.zone_id = packet.zone_id;
    m.service_port = packet.service_port;
    m.seq = 0;
    if (!m.is_valid()) {
        return false;  // Zero component id on the dead member is illegal (fleet identity invariant)
    }
    const auto raw_kind = packet.reserved0;
    if (raw_kind != static_cast<std::uint8_t>(DeathKind::TtlExpired) &&
        raw_kind != static_cast<std::uint8_t>(DeathKind::ChildDied) &&
        raw_kind != static_cast<std::uint8_t>(DeathKind::GaveUp)) {
        return false;  // Out-of-range kind: drop whole packet
    }
    out.member = m;
    out.kind = static_cast<DeathKind>(raw_kind);
    out.exit_code = packet.seq;  // seq bytes reused as the ChildDied exit code
    return true;
}

DeathNotifier::DeathNotifier(BeaconTransport& transport,
                             std::uint32_t heartbeat_interval_ms)
    : transport_(&transport)
    , interval_ms_(heartbeat_interval_ms) {
}

bool DeathNotifier::on_subscribe(std::uint64_t component_id,
                                 std::uint16_t service_port,
                                 const std::string& host,
                                 std::uint64_t now_ms) {
    if (component_id == 0 || service_port == 0) {
        return false;  // Reject if either identity or reply endpoint is missing
    }
    auto it = std::find_if(subscribers_.begin(), subscribers_.end(),
                           [&](const Subscriber& s) {
                               return s.component_id == component_id;
                           });
    if (it != subscribers_.end()) {
        it->host = host;  // Refresh: endpoint may migrate, last_seen renewed (idempotent)
        it->port = service_port;
        it->last_seen_ms = now_ms;
        return false;
    }
    subscribers_.push_back(Subscriber{component_id, host, service_port, now_ms});
    return true;
}

void DeathNotifier::expire(std::uint64_t now_ms) {
    const std::uint64_t ttl = ttl_ms();
    subscribers_.erase(std::remove_if(subscribers_.begin(), subscribers_.end(),
                                      [&](const Subscriber& s) {
                                          return now_ms - s.last_seen_ms > ttl;
                                      }),
                       subscribers_.end());
}

bool DeathNotifier::notify(const MemberId& dead, DeathKind kind,
                           std::uint32_t exit_code) {
    if (subscribers_.empty()) {
        return true;
    }
    if (!dead.is_valid()) {
        return false;
    }
    WirePacket p;
    p.op = Op::DeathNotify;
    p.reserved0 = static_cast<std::uint8_t>(kind);
    p.component_id = dead.component_id;
    p.zone_id = dead.zone_id;
    p.service_port = dead.service_port;
    p.seq = exit_code;
    std::uint8_t buf[kWireSize];
    p.encode_to(buf);

    bool any_sent = false;
    for (const auto& s : subscribers_) {
        if (transport_->send_to(s.host, s.port, buf)) {
            any_sent = true;
        }
    }
    return any_sent;
}

std::size_t DeathNotifier::subscriber_count() const noexcept {
    return subscribers_.size();
}

std::uint32_t DeathNotifier::ttl_ms() const noexcept {
    return interval_ms_ * DiscoveryRegistry::kDeathTtlFactor;
}

DeathListener::DeathListener(MemberId self, std::string directory_host,
                             std::uint16_t directory_port,
                             BeaconTransport& transport)
    : self_(self)
    , directory_host_(std::move(directory_host))
    , directory_port_(directory_port)
    , transport_(&transport) {
}

bool DeathListener::subscribe() {
    if (!self_.is_valid() || transport_ == nullptr) {
        return false;
    }
    WirePacket p;
    p.op = Op::DeathSubscribe;
    p.component_id = self_.component_id;
    p.zone_id = self_.zone_id;
    p.service_port = self_.service_port;  // Listening feed port (notification reply endpoint)
    std::uint8_t buf[kWireSize];
    p.encode_to(buf);
    return transport_->send_to(directory_host_, directory_port_, buf);
}

} // namespace apollo::net::discovery
