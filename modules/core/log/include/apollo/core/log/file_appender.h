#pragma once

#include "apollo/core/log/appender.h"
#include <fstream>
#include <mutex>
#include <string>
#include <chrono>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Log rotation mode
 */
enum class LogRotationMode {
    None,       ///< No rotation; a single file
    BySize,     ///< Rotate by file size
    ByDate,     ///< Rotate by date (one file per day)
    ByBoth      ///< Rotate by both size and date
};

/**
 * @brief Date division type
 */
enum class LogDateDivide {
    Daily,      ///< Divide by day
    Monthly     ///< Divide by month
};

/**
 * @brief File appender configuration
 */
struct FileAppenderConfig {
    std::string baseName = "app";           ///< Base file name (without extension)
    std::string extension = "log";          ///< File extension
    std::string directory = ".";            ///< Log directory
    size_t maxFileSize = 10 * 1024 * 1024; ///< Maximum size of a single file (bytes)
    int maxFiles = 100;                     ///< Maximum number of files to keep
    bool flushOnWrite = true;               ///< Flush immediately after each write
    bool appendMode = true;                 ///< Append instead of overwrite
    LogRotationMode rotationMode = LogRotationMode::ByBoth; ///< Rotation mode
    LogDateDivide dateDivide = LogDateDivide::Daily; ///< Date division type
    /// Structured line output (logging.md §5.1 external contract; rules in structured.h).
    /// Off by default: zero breakage for existing human-readable consumers; enabled in the apps/LoggerApp wiring batch.
    bool structuredOutput = false;

    static FileAppenderConfig daily() {
        FileAppenderConfig cfg;
        cfg.rotationMode = LogRotationMode::ByDate;
        return cfg;
    }

    static FileAppenderConfig bySize(size_t maxSize) {
        FileAppenderConfig cfg;
        cfg.rotationMode = LogRotationMode::BySize;
        cfg.maxFileSize = maxSize;
        return cfg;
    }

    static FileAppenderConfig single() {
        FileAppenderConfig cfg;
        cfg.rotationMode = LogRotationMode::None;
        return cfg;
    }
};

/**
 * @brief File log appender
 *
 * Supports rotating log files by size and date
 * - Size rotation: when the file exceeds the configured size, a new file is created (with _1, _2 ... suffixes)
 * - Date rotation: a new file is created every day (with a _YYYYMMDD suffix)
 * - Both: date suffix + size index (e.g. app_20241224_1.log)
 */
class FileAppender : public IAppender {
public:
    /**
     * @brief Constructor
     */
    explicit FileAppender(const FileAppenderConfig& config = FileAppenderConfig{});
    explicit FileAppender(const std::string& filePath);

    /**
     * @brief Destructor
     */
    ~FileAppender() override;

    // Non-copyable and non-movable
    FileAppender(const FileAppender&) = delete;
    FileAppender& operator=(const FileAppender&) = delete;
    FileAppender(FileAppender&&) = delete;
    FileAppender& operator=(FileAppender&&) = delete;

    /**
     * @brief Append a log record
     */
    void append(const LogRecord& record) override;

    /**
     * @brief Flush the buffer
     */
    void flush() override;

    /**
     * @brief Get the current file path
     */
    std::string getCurrentFilePath() const;

    /**
     * @brief Get the configuration
     */
    const FileAppenderConfig& getConfig() const { return config_; }

    /**
     * @brief Set the configuration
     */
    void setConfig(const FileAppenderConfig& config);

    /**
     * @brief Force a log rotation
     */
    void rotate();

private:
    FileAppenderConfig config_;
    mutable std::mutex mutex_;
    std::ofstream fileStream_;

    // Current file state
    std::string currentDate_;      ///< Current date string (YYYYMMDD)
    size_t currentFileIndex_ = 0;  ///< Current file index
    size_t currentFileSize_ = 0;   ///< Current file size

    /**
     * @brief Open the file
     */
    bool openFile(const std::string& filePath);

    /**
     * @brief Close the current file
     */
    void closeFile();

    /**
     * @brief Check whether rotation is needed
     */
    bool checkRotation(const LogRecord& record);

    /**
     * @brief Perform log rotation
     */
    void doRotation();

    /**
     * @brief Generate a file path
     */
    std::string generateFilePath(const std::string& date, size_t index) const;

    /**
     * @brief Get the current date string
     */
    std::string getCurrentDate() const;

    /**
     * @brief Get the current month string
     */
    std::string getCurrentMonth() const;

    /**
     * @brief Clean up expired log files
     */
    void cleanupOldFiles();

    /**
     * @brief Get the log file list (sorted by modification time)
     */
    std::vector<std::string> getLogFiles() const;

    /**
     * @brief Parse the date and index out of a file path
     */
    bool parseFileInfo(const std::string& fileName, std::string& date, size_t& index) const;

    /**
     * @brief Scan existing rotated files and return the next available index for the given date (max+1; 0 if none exist)
     */
    size_t nextFileIndexForDate(const std::string& date) const;

    /**
     * @brief Create the directory if it does not exist
     */
    bool ensureDirectoryExists(const std::string& dir);
};

/**
 * @brief Smart pointer type for the file appender
 */
using FileAppenderPtr = std::shared_ptr<FileAppender>;

} // namespace log
} // namespace core
} // namespace apollo
