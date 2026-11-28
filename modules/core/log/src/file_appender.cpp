/**
 * @file file_appender.cpp
 * @brief File log appender implementation
 */

#include "apollo/core/log/file_appender.h"
#include "apollo/core/log/log_record.h"
#include "apollo/core/log/structured.h"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <algorithm>
#include <regex>

namespace apollo {
namespace core {
namespace log {

namespace fs = std::filesystem;

//==============================================================================
// FileAppender implementation
//==============================================================================

FileAppender::FileAppender(const FileAppenderConfig& config)
    : config_(config)
{
    // Ensure the directory exists
    ensureDirectoryExists(config_.directory);

    // Startup resume: scan existing rotated files and take max sequence + 1 —
    // a same-day restart no longer overwrites old files of the same sequence
    // in append mode (new/old log interleaving defect, confirmed by a live run
    // on 2026-10-07)
    currentDate_ = getCurrentDate();
    currentFileIndex_ = nextFileIndexForDate(currentDate_);

    // Generate the initial file path and open it
    std::string filePath = generateFilePath(currentDate_, currentFileIndex_);
    openFile(filePath);
}

FileAppender::FileAppender(const std::string& filePath)
    : FileAppender()
{
    // Parse configuration from the file path
    fs::path path(filePath);
    config_.directory = path.parent_path().string();
    if (config_.directory.empty()) {
        config_.directory = ".";
    }
    config_.baseName = path.stem().string();
    config_.extension = path.extension().string();
    if (!config_.extension.empty() && config_.extension[0] == '.') {
        config_.extension = config_.extension.substr(1);
    }
}

FileAppender::~FileAppender() {
    closeFile();
}

void FileAppender::append(const LogRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Check level
    if (!isEnabled(record.getLevel())) {
        return;
    }

    // Check whether rotation is needed
    if (checkRotation(record)) {
        doRotation();
    }

    if (!fileStream_.is_open()) {
        return;
    }

    // Format and write (structuredOutput: structured lines follow the §5.1
    // external-ingestion contract; rules in structured.h)
    std::string message = config_.structuredOutput ? to_structured_line(record) : format(record);
    fileStream_ << message << std::endl;
    currentFileSize_ += message.length() + 1; // +1 for newline

    if (config_.flushOnWrite) {
        fileStream_.flush();
    }
}

void FileAppender::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fileStream_.is_open()) {
        fileStream_.flush();
    }
}

std::string FileAppender::getCurrentFilePath() const {
    return generateFilePath(currentDate_, currentFileIndex_);
}

void FileAppender::setConfig(const FileAppenderConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool wasOpen = fileStream_.is_open();
    closeFile();
    config_ = config;
    ensureDirectoryExists(config_.directory);
    if (wasOpen) {
        // Same terms as the constructor: reopening with new config also
        // resumes the sequence, never overwriting existing files
        currentDate_ = getCurrentDate();
        currentFileIndex_ = nextFileIndexForDate(currentDate_);
        openFile(generateFilePath(currentDate_, currentFileIndex_));
    }
}

void FileAppender::rotate() {
    std::lock_guard<std::mutex> lock(mutex_);
    doRotation();
}

bool FileAppender::openFile(const std::string& filePath) {
    closeFile();

    fileStream_.open(filePath, std::ios::out | std::ios::app);
    if (!fileStream_.is_open()) {
        std::cerr << "Failed to open log file: " << filePath << std::endl;
        return false;
    }

    // Get the current file size
    fileStream_.seekp(0, std::ios::end);
    currentFileSize_ = static_cast<size_t>(fileStream_.tellp());

    return true;
}

void FileAppender::closeFile() {
    if (fileStream_.is_open()) {
        fileStream_.close();
    }
}

bool FileAppender::checkRotation(const LogRecord& record) {
    if (!fileStream_.is_open()) {
        return true;
    }

    // Check date-based rotation
    if (config_.rotationMode == LogRotationMode::ByDate ||
        config_.rotationMode == LogRotationMode::ByBoth) {

        std::string newDate = (config_.dateDivide == LogDateDivide::Monthly)
            ? getCurrentMonth()
            : getCurrentDate();

        if (newDate != currentDate_) {
            return true;
        }
    }

    // Check size-based rotation
    if (config_.rotationMode == LogRotationMode::BySize ||
        config_.rotationMode == LogRotationMode::ByBoth) {

        std::string message = format(record);
        if (currentFileSize_ + message.length() + 1 > config_.maxFileSize) {
            return true;
        }
    }

    return false;
}

void FileAppender::doRotation() {
    // Close the current file
    closeFile();

    // Update date and sequence index
    std::string newDate = (config_.dateDivide == LogDateDivide::Monthly)
        ? getCurrentMonth()
        : getCurrentDate();

    if (newDate != currentDate_) {
        // Date changed: reset the sequence index
        currentDate_ = newDate;
        currentFileIndex_ = 0;
    } else {
        // Same day: increment the sequence index
        currentFileIndex_++;
    }

    // Open the new file
    std::string newFilePath = generateFilePath(currentDate_, currentFileIndex_);
    openFile(newFilePath);

    // Clean up expired files
    cleanupOldFiles();
}

std::string FileAppender::generateFilePath(const std::string& date, size_t index) const {
    std::ostringstream oss;
    oss << config_.directory;
    if (!config_.directory.empty() && config_.directory.back() != '/' &&
        config_.directory.back() != '\\') {
        oss << "/";
    }

    oss << config_.baseName;

    // Append the date suffix
    if (config_.rotationMode == LogRotationMode::ByDate ||
        config_.rotationMode == LogRotationMode::ByBoth) {
        if (!date.empty()) {
            oss << "_" << date;
        }
    }

    // Append the sequence suffix
    if (config_.rotationMode == LogRotationMode::BySize ||
        (config_.rotationMode == LogRotationMode::ByBoth && index > 0)) {
        oss << "_" << index;
    }

    // Append the extension
    if (!config_.extension.empty()) {
        oss << "." << config_.extension;
    }

    return oss.str();
}

std::string FileAppender::getCurrentDate() const {
    auto now = std::chrono::system_clock::now();
    time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm;

#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif

    std::ostringstream oss;
    oss << std::setfill('0')
        << std::setw(4) << (tm.tm_year + 1900)
        << std::setw(2) << (tm.tm_mon + 1)
        << std::setw(2) << tm.tm_mday;
    return oss.str();
}

std::string FileAppender::getCurrentMonth() const {
    auto now = std::chrono::system_clock::now();
    time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm;

#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif

    std::ostringstream oss;
    oss << std::setfill('0')
        << std::setw(4) << (tm.tm_year + 1900)
        << std::setw(2) << (tm.tm_mon + 1);
    return oss.str();
}

void FileAppender::cleanupOldFiles() {
    if (config_.maxFiles <= 0) {
        return;
    }

    auto files = getLogFiles();
    if (files.size() <= static_cast<size_t>(config_.maxFiles)) {
        return;
    }

    // Delete the oldest files
    size_t toDelete = files.size() - config_.maxFiles;
    for (size_t i = 0; i < toDelete; ++i) {
        try {
            fs::remove(files[i]);
        } catch (const std::exception& e) {
            std::cerr << "Failed to delete old log file: " << files[i]
                      << ", error: " << e.what() << std::endl;
        }
    }
}

std::vector<std::string> FileAppender::getLogFiles() const {
    std::vector<std::string> result;

    try {
        // Build the filename pattern
        std::string pattern = config_.baseName + "_";

        // Walk the directory
        for (const auto& entry : fs::directory_iterator(config_.directory)) {
            if (!entry.is_regular_file()) {
                continue;
            }

            std::string fileName = entry.path().filename().string();

            // Check whether the name matches the log file pattern
            if (fileName.find(pattern) != 0) {
                continue;
            }

            // Check the extension
            if (!config_.extension.empty()) {
                std::string ext = "." + config_.extension;
                if (fileName.size() < ext.size() ||
                    fileName.substr(fileName.size() - ext.size()) != ext) {
                    continue;
                }
            }

            result.push_back(entry.path().string());
        }

        // Sort by modification time (oldest first)
        std::sort(result.begin(), result.end(), [](const std::string& a, const std::string& b) {
            return fs::last_write_time(a) < fs::last_write_time(b);
        });

    } catch (const std::exception& e) {
        std::cerr << "Error listing log files: " << e.what() << std::endl;
    }

    return result;
}

size_t FileAppender::nextFileIndexForDate(const std::string& date) const {
    size_t maxIndex = 0;
    bool found = false;
    // ByDate/ByBoth filenames carry a date segment (parseable by
    // parseFileInfo); BySize carries a bare sequence number only
    const bool dateInName = (config_.rotationMode == LogRotationMode::ByDate ||
                             config_.rotationMode == LogRotationMode::ByBoth);
    const std::string pattern = config_.baseName + "_";

    try {
        for (const auto& entry : fs::directory_iterator(config_.directory)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const std::string fileName = entry.path().filename().string();
            if (fileName.find(pattern) != 0) {
                continue;
            }

            if (dateInName) {
                std::string fileDate;
                size_t fileIndex = 0;
                if (parseFileInfo(fileName, fileDate, fileIndex) && fileDate == date) {
                    found = true;
                    maxIndex = std::max(maxIndex, fileIndex);
                }
            } else {
                std::string rest = fileName.substr(pattern.size());
                if (!config_.extension.empty()) {
                    const std::string ext = "." + config_.extension;
                    if (rest.size() < ext.size() ||
                        rest.substr(rest.size() - ext.size()) != ext) {
                        continue;
                    }
                    rest = rest.substr(0, rest.size() - ext.size());
                }
                if (!rest.empty() &&
                    std::all_of(rest.begin(), rest.end(),
                                [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    found = true;
                    maxIndex = std::max(maxIndex,
                                        static_cast<size_t>(std::stoull(rest)));
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "Error scanning log files for rotation index: " << e.what()
                  << std::endl;
        return 0;
    }

    return found ? maxIndex + 1 : 0;
}

bool FileAppender::parseFileInfo(const std::string& fileName, std::string& date, size_t& index) const {
    // Build regexes: basename_YYYYMMDD_index.ext or basename_YYYYMMDD.ext
    std::string pattern = config_.baseName + "_";
    if (fileName.find(pattern) != 0) {
        return false;
    }

    std::string rest = fileName.substr(pattern.size());

    // Strip the extension
    if (!config_.extension.empty()) {
        std::string ext = "." + config_.extension;
        if (rest.size() < ext.size()) {
            return false;
        }
        if (rest.substr(rest.size() - ext.size()) != ext) {
            return false;
        }
        rest = rest.substr(0, rest.size() - ext.size());
    }

    // Try to parse date and sequence index
    std::regex dateIndexRegex(R"((\d{8})(?:_(\d+))?)");
    std::regex monthIndexRegex(R"((\d{6})(?:_(\d+))?)"); // monthly rotation

    std::smatch match;
    if (config_.dateDivide == LogDateDivide::Monthly &&
        std::regex_match(rest, match, monthIndexRegex)) {
        date = match[1].str();
        index = match[2].matched ? std::stoull(match[2]) : 0;
        return true;
    } else if (std::regex_match(rest, match, dateIndexRegex)) {
        date = match[1].str();
        index = match[2].matched ? std::stoull(match[2]) : 0;
        return true;
    }

    return false;
}

bool FileAppender::ensureDirectoryExists(const std::string& dir) {
    if (dir.empty() || dir == ".") {
        return true;
    }

    try {
        if (!fs::exists(dir)) {
            fs::create_directories(dir);
        }
        return true;
    } catch (const std::exception& e) {
        std::cerr << "Failed to create directory: " << dir
                  << ", error: " << e.what() << std::endl;
        return false;
    }
}

} // namespace log
} // namespace core
} // namespace apollo
