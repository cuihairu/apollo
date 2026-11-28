#pragma once

#include <unordered_map>
#include <variant>
#include <string>
#include <memory>
#include <functional>
#include <vector>
#include <mutex>
#include <atomic>

namespace apollo {

/// Attribute value type
using AttributeValue = std::variant<
    int32_t, int64_t,
    float, double,
    bool, std::string
>;

/// Attribute type enum
enum class AttributeType : uint8_t {
    INT32 = 0,
    INT64 = 1,
    FLOAT = 2,
    DOUBLE = 3,
    BOOL = 4,
    STRING = 5
};

/// Attribute definition
struct AttributeDef {
    uint32_t id;                    // attribute ID
    std::string name;               // attribute name
    AttributeType type;             // attribute type
    AttributeValue defaultValue;    // default value
    AttributeValue minValue;        // minimum value
    AttributeValue maxValue;        // maximum value
    bool persistent;                // whether persisted
    bool syncToClient;              // whether synced to the client
};

/// Attribute change event
struct AttributeChangeEvent {
    uint64_t objectId;              // object ID
    uint32_t attributeId;           // attribute ID
    AttributeValue oldValue;        // previous value
    AttributeValue newValue;        // new value
};

/// Attribute container
class AttributeContainer {
public:
    AttributeContainer() = default;
    explicit AttributeContainer(uint64_t objectId) : objectId_(objectId) {}

    /// Set an attribute
    bool SetAttribute(uint32_t attributeId, const AttributeValue& value);

    /// Get an attribute
    bool GetAttribute(uint32_t attributeId, AttributeValue& value) const;

    /// Get an attribute (with default value)
    template<typename T>
    T GetAttribute(uint32_t attributeId, const T& defaultValue = T{}) const {
        AttributeValue value;
        if (GetAttribute(attributeId, value)) {
            try {
                return std::get<T>(value);
            } catch (...) {}
        }
        return defaultValue;
    }

    /// Add to an attribute value
    bool AddAttribute(uint32_t attributeId, const AttributeValue& delta);

    /// Set attributes in bulk
    void SetAttributes(const std::vector<std::pair<uint32_t, AttributeValue>>& attrs);

    /// Get all attributes
    const std::unordered_map<uint32_t, AttributeValue>& GetAllAttributes() const;

    /// Clear all attributes
    void Clear();

    /// Set the attribute change listener
    void SetChangeListener(std::function<void(const AttributeChangeEvent&)> listener) {
        listener_ = listener;
    }

private:
    uint64_t objectId_;
    std::unordered_map<uint32_t, AttributeValue> attributes_;
    std::function<void(const AttributeChangeEvent&)> listener_;
    mutable std::mutex mutex_;
};

/// Attribute manager
class AttributeManager {
public:
    static AttributeManager& Instance() {
        static AttributeManager instance;
        return instance;
    }

    /// Register an attribute definition
    bool RegisterAttribute(const AttributeDef& def);

    /// Get an attribute definition
    const AttributeDef* GetAttributeDef(uint32_t attributeId) const;

    /// Get all attribute definitions
    const std::unordered_map<uint32_t, AttributeDef>& GetAllAttributes() const {
        return attributeDefs_;
    }

    /// Create an attribute container
    std::shared_ptr<AttributeContainer> CreateContainer(uint64_t objectId);

    /// Get an attribute container
    std::shared_ptr<AttributeContainer> GetContainer(uint64_t objectId);

    /// Destroy an attribute container
    void DestroyContainer(uint64_t objectId);

    /// Load attribute definitions from config
    bool LoadFromConfig(const std::string& configFile);

private:
    AttributeManager() = default;
    ~AttributeManager() = default;

    std::unordered_map<uint32_t, AttributeDef> attributeDefs_;
    std::unordered_map<uint64_t, std::shared_ptr<AttributeContainer>> containers_;
    mutable std::mutex mutex_;
};

/// Convenience attribute-access macros
#define GET_ATTR(container, id, type) \
    (container)->GetAttribute<type>(id)

#define SET_ATTR(container, id, value) \
    (container)->SetAttribute(id, value)

#define ADD_ATTR(container, id, value) \
    (container)->AddAttribute(id, value)

}  // namespace apollo