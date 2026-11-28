#pragma once

#include "apollo/game/base/avatar.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace apollo::game::base {

class AvatarManager {
public:
    using AvatarPtr = std::shared_ptr<Avatar>;

    AvatarPtr activate(std::uint64_t player_id);
    AvatarPtr find(std::uint64_t player_id) const;
    void deactivate(std::uint64_t player_id);
    [[nodiscard]] std::size_t avatar_count() const;
    // Snapshot (P0-4): for shutdown flush / auto-save walking dirty Avatars;
    // pointers copied under the lock, no lock held during the walk
    [[nodiscard]] std::vector<AvatarPtr> snapshot() const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, AvatarPtr> avatars_;
};

} // namespace apollo::game::base
