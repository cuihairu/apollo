#pragma once
//
// AttrDelta — attribute delta entry encoding (attribute-sync §7.1).
//
// Wire encoding layout (varint/zigzag):
//   attr_id: varint (u32)
//   value:   zigzag varint (s64)
//   change_n: varint (u32, merge count, for diagnostics)
//
// No protobuf — a minimal hand-written varint/zigzag codec, zero dependencies.
//

#include <cstdint>
#include <optional>
#include <vector>

namespace apollo::game::attrsync {

struct AttrDelta {
    std::uint32_t attr_id = 0;
    std::int64_t value = 0;
    std::uint32_t change_n = 0;

    // Encode into a byte string
    [[nodiscard]] std::vector<std::uint8_t> encode() const;

    // Decode from a byte string (returns nullopt on failure)
    [[nodiscard]] static std::optional<AttrDelta> decode(const std::vector<std::uint8_t>& data);

    // Decode from a byte string (cursor style, returns bytes consumed; returns nullopt on failure)
    [[nodiscard]] static std::optional<std::size_t> decode_into(const std::vector<std::uint8_t>& data,
                                                                 std::size_t offset,
                                                                 AttrDelta& out);
};

// varint/zigzag primitives (exposed for reuse by tests and other modules)
[[nodiscard]] std::vector<std::uint8_t> encode_varint(std::uint64_t value);
[[nodiscard]] std::optional<std::pair<std::uint64_t, std::size_t>> decode_varint(
    const std::vector<std::uint8_t>& data, std::size_t offset);

[[nodiscard]] std::vector<std::uint8_t> encode_zigzag(std::int64_t value);
[[nodiscard]] std::int64_t decode_zigzag(std::uint64_t value);

}  // namespace apollo::game::attrsync
