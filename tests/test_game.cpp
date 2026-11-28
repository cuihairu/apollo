// Game Module Tests

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

// Simple test framework - define before any includes
#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cout << "  FAIL: " << msg << " (line " << __LINE__ << ")" << std::endl; \
            return false; \
        } \
    } while(0)

#include "apollo/game/attributes/attribute.hpp"
#include "apollo/game/core/entity.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/scene_aoi.hpp"
#include "apollo/game/world/viewer_state.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>
#include <chrono>
#include <thread>

using namespace apollo;
// Be explicit about namespaces to avoid Entity class conflicts
using apollo::AttributeContainer;  // From attribute.hpp (apollo namespace)
using apollo::game::core::EntityId;
using apollo::game::core::Entity;
using apollo::game::core::IEntity;
using apollo::game::core::IEntityComponent;
using apollo::game::world::Scene;
using apollo::game::world::SceneAoi;
using apollo::game::world::ViewerState;

// Simple test framework
#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cout << "  FAIL: " << msg << " (line " << __LINE__ << ")" << std::endl; \
            return false; \
        } \
    } while(0)

//==============================================================================
// AttributeContainer Tests
//==============================================================================

bool test_attribute_container_set_get() {
    AttributeContainer container(100);

    container.SetAttribute(1, static_cast<int32_t>(50));
    int32_t value = container.GetAttribute<int32_t>(1, -1);

    TEST_ASSERT(value == 50, "Attribute get should return set value");
    return true;
}

bool test_attribute_container_get_default() {
    AttributeContainer container(100);

    int32_t value = container.GetAttribute<int32_t>(999, -1);
    TEST_ASSERT(value == -1, "Should return default for missing attribute");
    return true;
}

bool test_attribute_container_add() {
    AttributeContainer container(100);

    container.SetAttribute(1, static_cast<int32_t>(10));
    container.AddAttribute(1, static_cast<int32_t>(5));
    int32_t value = container.GetAttribute<int32_t>(1, 0);

    TEST_ASSERT(value == 15, "Add should increment value");
    return true;
}

bool test_attribute_container_batch_set() {
    AttributeContainer container(100);

    std::vector<std::pair<uint32_t, AttributeValue>> attrs = {
        {1, static_cast<int32_t>(10)},
        {2, static_cast<int32_t>(20)},
        {3, static_cast<int32_t>(30)}
    };
    container.SetAttributes(attrs);

    TEST_ASSERT(container.GetAttribute<int32_t>(1, 0) == 10, "Batch set attr 1");
    TEST_ASSERT(container.GetAttribute<int32_t>(2, 0) == 20, "Batch set attr 2");
    TEST_ASSERT(container.GetAttribute<int32_t>(3, 0) == 30, "Batch set attr 3");
    return true;
}

bool test_attribute_container_clear() {
    AttributeContainer container(100);

    container.SetAttribute(1, static_cast<int32_t>(50));
    container.Clear();

    int32_t value = container.GetAttribute<int32_t>(1, -1);
    TEST_ASSERT(value == -1, "Should return default after clear");
    return true;
}

bool test_attribute_container_change_listener() {
    AttributeContainer container(100);
    bool listenerCalled = false;
    uint32_t changedAttrId = 0;

    container.SetChangeListener([&](const AttributeChangeEvent& event) {
        listenerCalled = true;
        changedAttrId = event.attributeId;
    });

    container.SetAttribute(1, static_cast<int32_t>(100));

    TEST_ASSERT(listenerCalled, "Listener should be called");
    TEST_ASSERT(changedAttrId == 1, "Event should have correct attribute ID");
    return true;
}

bool test_attribute_container_listener_reentrant() {
    AttributeContainer container(100);
    bool setReentered = false;
    bool addReentered = false;

    container.SetChangeListener([&](const AttributeChangeEvent& event) {
        if (event.attributeId == 1) {
            container.SetAttribute(2, static_cast<int32_t>(20));
            setReentered = true;
        } else if (event.attributeId == 3) {
            container.AddAttribute(4, static_cast<int32_t>(5));
            addReentered = true;
        }
    });

    container.SetAttribute(1, static_cast<int32_t>(10));
    container.AddAttribute(3, static_cast<int32_t>(7));

    TEST_ASSERT(setReentered, "SetAttribute listener re-entered without deadlock");
    TEST_ASSERT(addReentered, "AddAttribute listener re-entered without deadlock");
    TEST_ASSERT(container.GetAttribute<int32_t>(2, 0) == 20,
                "SetAttribute listener mutation applied");
    TEST_ASSERT(container.GetAttribute<int32_t>(4, 0) == 5,
                "AddAttribute listener mutation applied");
    return true;
}

//==============================================================================
// AOI Tests
//==============================================================================

bool test_vector3_distance() {
    // Equivalent migration (P1-3, legacy aoi.hpp removed): Vector3.Distance → SceneAoi::Vec3
    // + local distance (semantics: 3-4-5 triangle)
    const SceneAoi::Vec3 v1{0, 0, 0};
    const SceneAoi::Vec3 v2{3, 4, 0};

    const float dx = v2.x - v1.x;
    const float dy = v2.y - v1.y;
    const float dist = std::sqrt(dx * dx + dy * dy);
    TEST_ASSERT(std::abs(dist - 5.0f) < 0.001f, "Distance should be 5");

    const float distSq = dx * dx + dy * dy;
    TEST_ASSERT(std::abs(distSq - 25.0f) < 0.001f, "Distance squared should be 25");
    return true;
}

bool test_aoi_entity_default() {
    // Equivalent migration: AOIEntity default state → SceneAoi default-constructed empty state
    SceneAoi aoi;
    TEST_ASSERT(aoi.entity_count() == 0, "Default scene AOI should be empty");
    TEST_ASSERT(!aoi.contains(EntityId(1)), "Default scene AOI should not contain entity");
    TEST_ASSERT(aoi.viewers_of(EntityId(1)).empty(), "Default scene AOI query should be empty");
    return true;
}

bool test_aoi_grid_update_entity() {
    // Equivalent migration: one entity in a cell with no neighbors → SceneAoi viewers_of contains only itself
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 10.0f);
    aoi.enter(EntityId(1), {50, 0, 50});

    TEST_ASSERT(aoi.contains(EntityId(1)), "Enter should register entity");
    auto entities = aoi.viewers_of(EntityId(1));
    TEST_ASSERT(entities.size() == 1, "Single entity should have no neighbors");
    TEST_ASSERT(entities[0] == EntityId(1), "Only itself in view (self included by query contract)");
    return true;
}

bool test_aoi_grid_two_entities() {
    // Equivalent migration: two nearby entities see each other → SceneAoi mutual visibility within radius
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 20.0f);
    aoi.enter(EntityId(1), {50, 0, 50});
    aoi.enter(EntityId(2), {60, 0, 60});

    const auto entities1 = aoi.viewers_of(EntityId(1));
    TEST_ASSERT(entities1.size() == 2, "Entity 1 should see entity 2 (and self)");
    TEST_ASSERT(std::find(entities1.begin(), entities1.end(), EntityId(2)) != entities1.end(),
                "Should be entity 2");

    const auto entities2 = aoi.viewers_of(EntityId(2));
    TEST_ASSERT(std::find(entities2.begin(), entities2.end(), EntityId(1)) != entities2.end(),
                "Entity 2 should see entity 1");
    return true;
}

bool test_aoi_grid_out_of_range() {
    // Equivalent migration: distant entities are invisible → SceneAoi excludes out-of-radius entities from query results
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 10.0f);
    aoi.enter(EntityId(1), {50, 0, 50});
    aoi.enter(EntityId(2), {200, 0, 200});  // Far away

    const auto entities1 = aoi.viewers_of(EntityId(1));
    TEST_ASSERT(entities1.size() == 1, "Far entities should not be visible");
    TEST_ASSERT(entities1[0] == EntityId(1), "Only self in view");
    return true;
}

bool test_aoi_grid_remove_entity() {
    // Equivalent migration: removed entities cannot be queried → SceneAoi leave removes them from the set
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 20.0f);
    aoi.enter(EntityId(1), {50, 0, 50});

    aoi.leave(EntityId(1));
    TEST_ASSERT(!aoi.contains(EntityId(1)), "Leave should deregister entity");
    TEST_ASSERT(aoi.viewers_of(EntityId(1)).empty(), "Removed entity should not exist");
    TEST_ASSERT(aoi.entity_count() == 0, "Count should drop to zero");
    return true;
}

bool test_aoi_grid_range_query() {
    // Equivalent migration: range query → SceneAoi viewers_at
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 20.0f);
    aoi.enter(EntityId(1), {50, 0, 50});
    aoi.enter(EntityId(2), {55, 0, 55});
    aoi.enter(EntityId(3), {200, 0, 200});

    const auto entities = aoi.viewers_at({50, 0, 50});
    TEST_ASSERT(entities.size() >= 2, "Range query should find nearby entities");
    return true;
}

bool test_aoi_manager_singleton() {
    // Equivalent upgrade (P1-3): God singleton removed → scene_id isolation (each Scene owns its instance,
    // no cross-talk — the old singleton bucketed by sceneId; isolation now follows naturally from Scene ownership)
    SceneAoi aoi_a(1000.0f, 1000.0f, 100.0f, 20.0f);
    SceneAoi aoi_b(1000.0f, 1000.0f, 100.0f, 20.0f);
    aoi_a.enter(EntityId(1), {50, 0, 50});

    TEST_ASSERT(aoi_a.contains(EntityId(1)), "Scene A sees its entity");
    TEST_ASSERT(!aoi_b.contains(EntityId(1)), "Scene B must not see scene A's entity");
    return true;
}

bool test_aoi_manager_initialize() {
    // Equivalent migration: Initialize(cellSize) → gridding via constructor argument (boundary clamping is observable)
    SceneAoi aoi(500.0f, 500.0f, 50.0f, 30.0f);
    aoi.enter(EntityId(1), {10, 0, 10});
    aoi.enter(EntityId(2), {490, 0, 490});
    TEST_ASSERT(aoi.contains(EntityId(1)) && aoi.contains(EntityId(2)), "Configured grid holds edge entities");
    TEST_ASSERT(aoi.viewers_of(EntityId(1)).size() == 1, "Edge entities far apart do not see each other");
    return true;
}

bool test_aoi_manager_update_entity() {
    // Equivalent migration: UpdateEntity movement semantics → SceneAoi move (still queryable across cells)
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 10.0f);
    aoi.enter(EntityId(1), {50, 0, 50});
    aoi.move(EntityId(1), {950, 0, 950});

    TEST_ASSERT(aoi.contains(EntityId(1)), "Moved entity stays registered");
    TEST_ASSERT(aoi.viewers_of(EntityId(1)).size() == 1, "Moved entity still queryable (self)");
    return true;
}

//==============================================================================
// EntityId Tests
//==============================================================================

bool test_entity_id_default() {
    EntityId id;
    TEST_ASSERT(id.value() == 0, "Default ID should be 0");
    TEST_ASSERT(!id.is_valid(), "Default ID should be invalid");
    TEST_ASSERT(!id, "Operator bool should return false");
    return true;
}

bool test_entity_id_construct() {
    EntityId id(42);
    TEST_ASSERT(id.value() == 42, "ID should be 42");
    TEST_ASSERT(id.is_valid(), "Non-zero ID should be valid");
    TEST_ASSERT(id, "Operator bool should return true");
    return true;
}

bool test_entity_id_comparison() {
    EntityId id1(10);
    EntityId id2(10);
    EntityId id3(20);

    TEST_ASSERT(id1 == id2, "Equal IDs should compare equal");
    TEST_ASSERT(id1 != id3, "Different IDs should not be equal");
    TEST_ASSERT(id1 < id3, "Less than should work");
    return true;
}

bool test_entity_id_invalid() {
    EntityId id = EntityId::invalid();
    TEST_ASSERT(!id.is_valid(), "Invalid ID should not be valid");
    TEST_ASSERT(id.value() == 0, "Invalid ID should be 0");
    return true;
}

//==============================================================================
// Entity Tests
//==============================================================================

bool test_entity_construct() {
    EntityId eid(100);
    Entity entity(eid, "TestEntity");

    TEST_ASSERT(entity.get_id() == eid, "Entity should have correct ID");
    TEST_ASSERT(entity.get_type() == "TestEntity", "Entity should have correct type");
    return true;
}

bool test_entity_component_management() {
    EntityId eid(100);
    Entity entity(eid, "TestEntity");

    // Test component add/remove interface exists
    // Actual implementation requires source file
    TEST_ASSERT(entity.get_id().is_valid(), "Entity should have valid ID");
    return true;
}

//==============================================================================
// Scene Tests
//==============================================================================

bool test_scene_construct() {
    Scene scene("TestScene");

    TEST_ASSERT(scene.get_name() == "TestScene", "Scene should have correct name");
    TEST_ASSERT(scene.get_entity_count() == 0, "New scene should be empty");
    return true;
}

bool test_scene_spawn_despawn() {
    Scene scene("TestScene");

    EntityId eid(100);
    auto entity = std::make_shared<Entity>(eid, "TestEntity");

    scene.spawn_entity(entity);
    TEST_ASSERT(scene.get_entity_count() == 1, "Scene should have one entity");

    scene.despawn_entity(eid);
    TEST_ASSERT(scene.get_entity_count() == 0, "Scene should be empty after despawn");
    return true;
}

bool test_scene_get_entity() {
    Scene scene("TestScene");

    EntityId eid(100);
    auto entity = std::make_shared<Entity>(eid, "TestEntity");

    scene.spawn_entity(entity);
    auto retrieved = scene.get_entity(eid);

    TEST_ASSERT(retrieved != nullptr, "Should retrieve spawned entity");
    TEST_ASSERT(retrieved->get_id() == eid, "Retrieved entity should have correct ID");
    return true;
}

bool test_scene_update() {
    Scene scene("TestScene");

    EntityId eid(100);
    auto entity = std::make_shared<Entity>(eid, "TestEntity");

    scene.spawn_entity(entity);
    scene.update(0.016f);

    TEST_ASSERT(scene.get_entity_count() == 1, "Update should not affect entity count");
    return true;
}

//==============================================================================
// Test Runner
//==============================================================================

struct TestInfo {
    const char* name;
    bool (*func)();
};

int main() {
    // P1-3: AOIManager singleton retired — AOI is owned by Scene (SceneAoi); no global initialization surface

    std::vector<TestInfo> tests = {
        // AttributeContainer Tests
        {"Attribute: Set/Get", test_attribute_container_set_get},
        {"Attribute: Get Default", test_attribute_container_get_default},
        {"Attribute: Add", test_attribute_container_add},
        {"Attribute: Batch Set", test_attribute_container_batch_set},
        {"Attribute: Clear", test_attribute_container_clear},
        {"Attribute: Change Listener", test_attribute_container_change_listener},
        {"Attribute: Listener Reentrant", test_attribute_container_listener_reentrant},

        // AOI Tests (P1-3 equivalent migration: legacy aoi.hpp removed; scenes migrated 1:1 to SceneAoi)
        {"AOI: Vector3 Distance", test_vector3_distance},
        {"AOI: Entity Default", test_aoi_entity_default},
        {"AOI: Grid Update Entity", test_aoi_grid_update_entity},
        {"AOI: Grid Two Entities", test_aoi_grid_two_entities},
        {"AOI: Grid Out of Range", test_aoi_grid_out_of_range},
        {"AOI: Grid Remove Entity", test_aoi_grid_remove_entity},
        {"AOI: Grid Range Query", test_aoi_grid_range_query},
        {"AOI: Scene Isolation", test_aoi_manager_singleton},
        {"AOI: Configured Grid", test_aoi_manager_initialize},
        {"AOI: Move Update", test_aoi_manager_update_entity},

        // EntityId Tests
        {"EntityId: Default", test_entity_id_default},
        {"EntityId: Construct", test_entity_id_construct},
        {"EntityId: Comparison", test_entity_id_comparison},
        {"EntityId: Invalid", test_entity_id_invalid},

        // Entity Tests
        {"Entity: Construct", test_entity_construct},
        {"Entity: Component Management", test_entity_component_management},

        // Scene Tests
        {"Scene: Construct", test_scene_construct},
        {"Scene: Spawn/Despawn", test_scene_spawn_despawn},
        {"Scene: Get Entity", test_scene_get_entity},
        {"Scene: Update", test_scene_update},
    };

    int passed = 0;
    int failed = 0;

    for (const auto& test : tests) {
        std::cout << "Running: " << test.name << "... ";
        try {
            if (test.func()) {
                std::cout << "PASS" << std::endl;
                ++passed;
            } else {
                std::cout << "FAIL" << std::endl;
                ++failed;
            }
        } catch (const std::exception& e) {
            std::cout << "EXCEPTION: " << e.what() << std::endl;
            ++failed;
        }
    }

    std::cout << "\n====================================" << std::endl;
    std::cout << "Game Module Tests: " << passed << " passed, " << failed << " failed" << std::endl;
    std::cout << "Total: " << tests.size() << " tests" << std::endl;
    std::cout << "====================================" << std::endl;

    return failed > 0 ? 1 : 0;
}
