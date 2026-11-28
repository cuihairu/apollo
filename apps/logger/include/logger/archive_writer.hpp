#pragma once

#include <functional>
#include <fstream>
#include <string>

namespace logger {

// Collector archive writer (the logging.md §5 collector "disk rotation" duty):
// daily rotation + retention cleanup, with rotation semantics reusing the
// existing FileAppender behavior (P3-3 batch C) -- close the old file and open
// the new one under its current-day name, no rename (rename's atomic semantics
// belong to the §7 external-tail face); a same-day restart continues appending
// to the same file (durability first on the collection face: a hard kill
// cannot swallow buffered lines).
//
// File name <base>_<date>.log (same as the FileAppender ByDate scheme; a
// fixed-width date plus no sequence number means lexicographic order is
// exactly chronological order, so the retrieval face sorting *.log yields
// chronological order and the follow offset keys are independent of sorting).
//
// Single-writer discipline: receive and archiving both run inside a tick of
// the host serve loop (same contract as logger_serve.cpp); this class takes no
// locks -- the same discipline as the discovery library's "single-threaded
// caller drives it" rule.
class ArchiveWriter {
public:
    struct Config {
        std::string directory;                ///< archive directory (filled in by the caller by default)
        std::string base_name = "collector";  ///< file name stem
        int max_files = 30;                   ///< retention count (<=0 = no cleanup)
    };

    // Date seam: defaults to the wall clock; tests inject a fake date to force
    // a day boundary.
    using DateProvider = std::function<std::string()>;

    explicit ArchiveWriter(Config config);

    // Create the directory and open the current-day file (append mode
    // continues an existing file); false = assembly failure (startup error).
    bool open();

    void set_date_provider(DateProvider provider) { date_provider_ = std::move(provider); }

    // Write one line to disk: rotate first if the day changed, then flush
    // after writing (per-line durability, same contract as the pre-archive
    // shape).
    void write_line(const std::string& line);

    void flush();
    const std::string& current_path() const { return current_path_; }

private:
    void rotate_to(const std::string& date);
    void cleanup_old_files();
    std::string path_for(const std::string& date) const;

    Config config_;
    DateProvider date_provider_;
    std::ofstream stream_;
    std::string current_date_;
    std::string current_path_;
};

// Wall-clock date (YYYYMMDD, local time zone) -- the default DateProvider.
std::string archive_today();

// Parse the retention count (APOLLO_LOGGER_ARCHIVE_MAX_FILES): unset/empty/
// malformed = the default 30; <=0 disables cleanup.
int max_files_from_env(const char* value);

}  // namespace logger
