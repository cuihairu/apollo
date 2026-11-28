#pragma once

#include <string>
#include <memory>
#include <typeinfo>
#include <functional>

namespace apollo {

/// Config loader interface
class IConfigLoader {
public:
    virtual ~IConfigLoader() = default;

    /// Load the config
    virtual bool Load(const std::string& filePath) = 0;

    /// Reload
    virtual bool Reload(const std::string& filePath) = 0;

    /// Validate the config
    virtual bool Validate(const std::string& filePath) = 0;

    /// Get the config data
    virtual void* GetData() = 0;

    /// Get the config type
    virtual const std::type_info& GetType() = 0;

    /// Get the last-modified timestamp
    virtual uint64_t GetLastModified() const = 0;
};

/// Templated config loader
template<typename T>
class ConfigLoader : public IConfigLoader {
public:
    using ConfigPtr = std::shared_ptr<T>;
    using ParseFunc = std::function<ConfigPtr(const std::string&)>;
    using ValidateFunc = std::function<bool(const T&)>;

    ConfigLoader(ParseFunc parseFunc, ValidateFunc validateFunc)
        : parseFunc_(parseFunc), validateFunc_(validateFunc) {}

    bool Load(const std::string& filePath) override {
        try {
            // Read the file
            std::string content;
            if (!ReadFile(filePath, content)) {
                return false;
            }

            // Parse the config
            data_ = parseFunc_(content);
            if (!data_) {
                return false;
            }

            // Compute hash
            lastHash_ = CalculateHash(content);
            lastModified_ = GetFileModifiedTime(filePath);

            return true;
        } catch (const std::exception& e) {
            return false;
        }
    }

    bool Reload(const std::string& filePath) override {
        // Check whether the content changed
        std::string content;
        if (!ReadFile(filePath, content)) {
            return false;
        }

        std::string newHash = CalculateHash(content);
        if (newHash == lastHash_) {
            return true;  // content unchanged
        }

        // Create the new config
        auto newData = parseFunc_(content);
        if (!newData) {
            return false;
        }

        // Atomic swap
        data_ = newData;
        lastHash_ = newHash;
        lastModified_ = GetFileModifiedTime(filePath);

        return true;
    }

    bool Validate(const std::string& filePath) override {
        // Basic validation
        if (!FileExists(filePath)) {
            return false;
        }

        // Load and validate
        std::string content;
        if (!ReadFile(filePath, content)) {
            return false;
        }

        auto tempData = parseFunc_(content);
        if (!tempData) {
            return false;
        }

        // Run detailed validation
        return validateFunc_(*tempData);
    }

    void* GetData() override {
        return data_.get();
    }

    const std::type_info& GetType() override {
        return typeid(T);
    }

    uint64_t GetLastModified() const override {
        return lastModified_;
    }

    /// Get the config data
    ConfigPtr GetConfig() const {
        return data_;
    }

private:
    ConfigPtr data_;
    std::string lastHash_;
    uint64_t lastModified_ = 0;
    ParseFunc parseFunc_;
    ValidateFunc validateFunc_;

    static std::string CalculateHash(const std::string& content);
    static bool ReadFile(const std::string& path, std::string& content);
    static bool FileExists(const std::string& path);
    static uint64_t GetFileModifiedTime(const std::string& path);
};

/// Lua config loader
class LuaConfigLoader {
public:
    static bool LoadLuaTable(const std::string& luaFile,
                           const std::string& tableName,
                           std::unordered_map<std::string, std::string>& result);
};

/// JSON config loader
class JsonConfigLoader {
public:
    static bool LoadJsonFile(const std::string& jsonFile,
                            std::unordered_map<std::string, std::string>& result);
};

}  // namespace apollo