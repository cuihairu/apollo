#pragma once

#include <string>
#include <unordered_map>
#include <map>
#include <vector>
#include <cstdint>
#include <type_traits>
#include <stdexcept>
#include <sstream>
#include <fstream>
#include <iostream>
#include <algorithm>

namespace apollo {
namespace config {

/**
 * @brief Field info
 */
struct FieldInfo {
    std::string stringValue;
    int32_t rowIndex = -1;
    int32_t columnIndex = -1;

    FieldInfo() = default;
    FieldInfo(std::string value, int32_t row = -1, int32_t col = -1)
        : stringValue(std::move(value)), rowIndex(row), columnIndex(col) {}
};

/**
 * @brief Load result
 */
struct LoadResult {
    bool success = false;
    std::string message;
    std::string fieldName;
    int32_t rowIndex = -1;
    int32_t columnIndex = -1;
    std::string context;

    LoadResult() = default;

    LoadResult(bool ok, std::string msg = {}, std::string field = {},
               int32_t row = -1, int32_t col = -1)
        : success(ok), message(std::move(msg)), fieldName(std::move(field)),
          rowIndex(row), columnIndex(col) {}

    static LoadResult error(std::string msg, std::string field = {},
                            int32_t row = -1, int32_t col = -1) {
        return LoadResult(false, std::move(msg), std::move(field), row, col);
    }

    static LoadResult ok(std::string msg = {}) {
        return LoadResult(true, std::move(msg));
    }

    LoadResult& withContext(std::string ctx) {
        context = std::move(ctx);
        return *this;
    }

    LoadResult& withColumn(int32_t col) {
        columnIndex = col;
        return *this;
    }
};

/**
 * @brief Table loader base class
 *
 * Parses formatted text table data.
 * Format: one record per line, fields separated by "*|*"
 * - Line 1: description
 * - Line 2: field names
 * - Line 3 onward: data rows
 */
class TableLoader {
public:
    TableLoader() = default;
    virtual ~TableLoader() = default;

    /**
     * @brief Load data from a file
     * @param filePath file path
     * @return whether it succeeded
     */
    bool loadFile(const std::string& filePath);

    /**
     * @brief Load data from a string
     * @param content file content
     * @return whether it succeeded
     */
    bool loadContent(const std::string& content);

    /**
     * @brief Callback after a row is read (override in subclasses)
     * @return returning false stops the load
     */
    virtual bool onRowRead() { return true; }

    /**
     * @brief Clear the data
     */
    virtual void cleanup() {
        fieldMap_.clear();
        headerMap_.clear();
    }

    /**
     * @brief Get a field's string value
     * @param fieldName field name
     * @param check whether to check existence
     * @return the field value
     */
    std::string getFieldString(const std::string& fieldName, bool check = true);

    /**
     * @brief Get a field value (type-safe)
     * @tparam T target type
     * @param fieldName field name
     * @return the field value
     */
    template<typename T>
    T getField(const std::string& fieldName);

    /**
     * @brief Get a description of the current position
     * @param fieldName field name
     * @return position description string
     */
    std::string getPosition(const std::string& fieldName) const;

    /**
     * @brief Stop loading and throw
     * @param reason reason for stopping
     */
    [[noreturn]] void stop(const std::string& reason = "");

    /**
     * @brief Get the table name / file name
     */
    const std::string& getTableName() const { return tableName_; }

    /**
     * @brief Get the total row count
     */
    int32_t getRowCount() const { return rowCount_; }

    /**
     * @brief Get the total column count
     */
    int32_t getColumnCount() const { return columnCount_; }

protected:
    int32_t currentRow_ = 0;
    int32_t currentCol_ = 0;

private:
    bool parseLine(char* data, int32_t index);
    void removeLineEnding(char* data);

    std::string tableName_;
    std::unordered_map<std::string, FieldInfo> fieldMap_;
    std::map<int32_t, std::string> headerMap_;
    int32_t rowCount_ = 0;
    int32_t columnCount_ = 0;
};

// ========== Template method implementations ==========

template<typename T>
T TableLoader::getField(const std::string& fieldName) {
    auto it = fieldMap_.find(fieldName);
    if (it == fieldMap_.end()) {
        stop("Field not found: [" + fieldName + "]");
    }

    currentRow_ = it->second.rowIndex;
    currentCol_ = it->second.columnIndex;

    const std::string& strValue = it->second.stringValue;

    if constexpr (std::is_same_v<T, std::string>) {
        return strValue;
    }
    else if constexpr (std::is_same_v<T, bool>) {
        return strValue == "1" || strValue == "true";
    }
    else if constexpr (std::is_floating_point_v<T>) {
        try {
            if constexpr (std::is_same_v<T, float>) {
                return static_cast<T>(std::stof(strValue));
            } else {
                return static_cast<T>(std::stod(strValue));
            }
        } catch (...) {
            stop("Field [" + fieldName + "] is not a valid float/double: " + strValue);
        }
    }
    else if constexpr (std::is_integral_v<T>) {
        try {
            if constexpr (std::is_signed_v<T>) {
                if constexpr (sizeof(T) <= 4) {
                    return static_cast<T>(std::stoi(strValue));
                } else {
                    return static_cast<T>(std::stoll(strValue));
                }
            } else {
                if constexpr (sizeof(T) <= 4) {
                    return static_cast<T>(std::stoul(strValue));
                } else {
                    return static_cast<T>(std::stoull(strValue));
                }
            }
        } catch (...) {
            stop("Field [" + fieldName + "] is not a valid integer: " + strValue);
        }
    }
    else {
        stop("Field [" + fieldName + "] has unsupported type");
    }

    return T{};
}

/**
 * @brief String utility functions
 */
namespace string_utils {

/**
 * @brief Trim whitespace from both ends of a string
 */
inline std::string trim(std::string str) {
    auto start = std::find_if_not(str.begin(), str.end(), [](unsigned char ch) {
        return !std::isspace(ch);
    });

    if (start == str.end()) {
        return "";
    }

    auto end = std::find_if_not(str.rbegin(), str.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base();

    return std::string(start, end);
}

/**
 * @brief Split a string by a delimiter
 * @param str input string
 * @param delimiter delimiter
 * @return list of split results
 */
inline std::vector<std::string> split(const std::string& str, const std::string& delimiter) {
    std::vector<std::string> result;

    if (str.empty()) {
        return result;
    }

    size_t start = 0;
    size_t end = str.find(delimiter);

    while (end != std::string::npos) {
        result.push_back(str.substr(start, end - start));
        start = end + delimiter.length();
        end = str.find(delimiter, start);
    }

    result.push_back(str.substr(start));
    return result;
}

/**
 * @brief Check whether a string starts with the given prefix
 */
inline bool startsWith(const std::string& str, const std::string& prefix) {
    if (prefix.size() > str.size()) {
        return false;
    }
    return str.compare(0, prefix.size(), prefix) == 0;
}

/**
 * @brief Check whether a string ends with the given suffix
 */
inline bool endsWith(const std::string& str, const std::string& suffix) {
    if (suffix.size() > str.size()) {
        return false;
    }
    return str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/**
 * @brief Convert to lowercase
 */
inline std::string toLower(std::string str) {
    std::transform(str.begin(), str.end(), str.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return str;
}

/**
 * @brief Convert to uppercase
 */
inline std::string toUpper(std::string str) {
    std::transform(str.begin(), str.end(), str.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    return str;
}

} // namespace string_utils

} // namespace config
} // namespace apollo
