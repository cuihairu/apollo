#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace apollo::game::core {

class EntityId {
public:
    constexpr EntityId() : id_(0) {}
    constexpr explicit EntityId(uint64_t id) : id_(id) {}

    constexpr uint64_t value() const { return id_; }
    constexpr bool is_valid() const { return id_ != 0; }
    constexpr explicit operator bool() const { return is_valid(); }

    constexpr bool operator==(const EntityId& other) const { return id_ == other.id_; }
    constexpr bool operator!=(const EntityId& other) const { return id_ != other.id_; }
    constexpr bool operator<(const EntityId& other) const { return id_ < other.id_; }

    static constexpr EntityId invalid() { return EntityId{}; }

private:
    uint64_t id_;
};

// Strong typing for player IDs (P0-2, object-model O-1/O-4):
// structurally identical to EntityId but with no implicit conversion between
// them — eliminating the class of compiler-invisible mistakes where an entity
// ID is passed as a player ID (historical defect in world_app.cpp:
// find_by_player(entity_id)). Semantic contract: PlayerId identifies a
// long-lived player object (Avatar domain); EntityId identifies an entity
// within a scene (Scene/Avatar domain). Cross-domain parameters require an
// explicit conversion.
class PlayerId {
public:
    constexpr PlayerId() : id_(0) {}
    constexpr explicit PlayerId(uint64_t id) : id_(id) {}

    constexpr uint64_t value() const { return id_; }
    constexpr bool is_valid() const { return id_ != 0; }
    constexpr explicit operator bool() const { return is_valid(); }

    constexpr bool operator==(const PlayerId& other) const { return id_ == other.id_; }
    constexpr bool operator!=(const PlayerId& other) const { return id_ != other.id_; }
    constexpr bool operator<(const PlayerId& other) const { return id_ < other.id_; }

    static constexpr PlayerId invalid() { return PlayerId{}; }

private:
    uint64_t id_;
};

// Hash required to use PlayerId as an unordered_map key
// (e.g. WorldSessionManager::player_index_)
struct PlayerIdHash {
    std::size_t operator()(const PlayerId& id) const noexcept {
        return std::hash<uint64_t>{}(id.value());
    }
};

class IEntity {
public:
    virtual ~IEntity() = default;

    virtual EntityId get_id() const = 0;
    virtual std::string get_type() const = 0;

    virtual void on_spawn() {}
    virtual void on_despawn() {}
    virtual void on_update(float delta_time) {}
};

using EntityPtr = std::shared_ptr<IEntity>;

class IEntityComponent {
public:
    virtual ~IEntityComponent() = default;

    virtual std::string get_type_name() const = 0;

    virtual void on_attach(IEntity* entity) {}
    virtual void on_detach() {}
    virtual void on_update(float delta_time) {}
};

using ComponentPtr = std::shared_ptr<IEntityComponent>;

class Entity : public IEntity {
public:
    explicit Entity(EntityId id, std::string type = "Entity")
        : id_(id), type_(std::move(type)) {}

    EntityId get_id() const override { return id_; }
    std::string get_type() const override { return type_; }

    void on_spawn() override;
    void on_despawn() override;
    void on_update(float delta_time) override;

    template <typename T>
    std::shared_ptr<T> add_component() {
        auto component = std::make_shared<T>();
        add_component(component);
        return component;
    }

    void add_component(ComponentPtr component);
    void remove_component(const std::string& component_type);

    // Header-only definition is intentional (template instantiation happens at
    // the call site — previously this was declared without a definition, and
    // any get_component<T> call failed to link)
    template <typename T>
    std::shared_ptr<T> get_component() const {
        static_assert(std::is_base_of_v<IEntityComponent, T>,
                      "get_component<T>: T must derive IEntityComponent");
        for (const auto& [name, component] : components_) {
            if (auto ptr = std::dynamic_pointer_cast<T>(component)) {
                return ptr;
            }
        }
        return nullptr;
    }

private:
    EntityId id_;
    std::string type_;
    std::unordered_map<std::string, ComponentPtr> components_;
};

} // namespace apollo::game::core

// std::hash specialization (kept with the type family; standard containers can
// use PlayerId as a key directly)
namespace std {
template <>
struct hash<apollo::game::core::PlayerId> {
    std::size_t operator()(const apollo::game::core::PlayerId& id) const noexcept {
        return std::hash<uint64_t>{}(id.value());
    }
};
} // namespace std
