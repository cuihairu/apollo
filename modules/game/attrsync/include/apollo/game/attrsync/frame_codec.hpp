#pragma once
//
// FrameCodec — AttrSyncFrame ↔ wire bytes（attribute-sync §7.1）。
//
// Encoding layout (varint, zero dependencies):
//   entity_id: varint(u64)
//   base_seq:  varint(u64)
//   flags:     varint(u8) — bit0 = is_snapshot
//   count:     varint(u32) — number of delta entries
//   deltas:    count × AttrDelta encoding (attr_id varint + value zigzag + change_n varint)
//
// Batch encoding: count(varint) + count × frame encoding
//

#include <cstdint>
#include <optional>
#include <vector>

#include "apollo/game/attrsync/attr_delta.hpp"
#include "apollo/game/attrsync/delta_builder.hpp"

namespace apollo::game::attrsync {

[[nodiscard]] std::vector<std::uint8_t> encode_frame(const AttrSyncFrame& frame);
[[nodiscard]] std::optional<AttrSyncFrame> decode_frame(const std::vector<std::uint8_t>& data);

[[nodiscard]] std::vector<std::uint8_t> encode_batch(const std::vector<AttrSyncFrame>& frames);
[[nodiscard]] std::optional<std::vector<AttrSyncFrame>> decode_batch(const std::vector<std::uint8_t>& data);

}  // namespace apollo::game::attrsync
