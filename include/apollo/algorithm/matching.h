/**
 * @file matching.h
 * @brief Player matching algorithm
 *
 * Typical use cases:
 * - PVP matchmaking (arena, ranked matches)
 * - Team matchmaking (dungeons, events)
 * - Cross-server matchmaking
 *
 * Features:
 * - ELO-based matching
 * - Dynamic widening based on wait time
 * - Multiple match modes (1v1, 3v3, 5v5, teams)
 * - Priority queue support (VIP players matched first)
 */

#pragma once

#include <cstdint>
#include <vector>
#include <queue>
#include <functional>
#include <unordered_map>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <cmath>

namespace apollo {
namespace algorithm {

//==============================================================================
// Match configuration
//==============================================================================

/**
 * @brief Match mode
 */
enum class MatchMode {
    OneVOne,       // 1v1
    ThreeVThree,   // 3v3
    FiveVFive,     // 5v5
    Custom         // Custom
};

/**
 * @brief Match request
 */
struct MatchRequest {
    uint64_t playerId;       // Player ID
    uint32_t teamId;         // Team ID (0 means solo)
    int32_t rating;          // ELO / rating
    int32_t minRating;       // Lowest accepted opponent rating
    int32_t maxRating;       // Highest accepted opponent rating
    int64_t waitTimeMs;      // Time waited so far
    int64_t requestTime;     // Request timestamp

    // Priority (VIP tier, etc.)
    int32_t priority = 0;

    // Extension data (for custom matching logic)
    void* userData = nullptr;

    MatchRequest() : playerId(0), teamId(0), rating(0),
                     minRating(0), maxRating(0), waitTimeMs(0),
                     requestTime(0), priority(0), userData(nullptr) {}

    MatchRequest(uint64_t pid, int32_t r)
        : playerId(pid), teamId(0), rating(r),
          minRating(r - 100), maxRating(r + 100),
          waitTimeMs(0), requestTime(getCurrentTimeMs()) {}
};

/**
 * @brief Match result
 */
struct MatchResult {
    std::vector<uint64_t> team1;  // Player IDs on team 1
    std::vector<uint64_t> team2;  // Player IDs on team 2
    int32_t avgRatingDiff;        // Average rating difference

    // Extension data
    void* userData = nullptr;
};

//==============================================================================
// Matcher configuration
//==============================================================================

/**
 * @brief Matcher configuration
 */
struct MatcherConfig {
    MatchMode mode = MatchMode::FiveVFive;

    int32_t initialRatingTolerance = 100;  // Initial rating tolerance
    int32_t maxRatingTolerance = 500;      // Maximum rating tolerance
    int64_t toleranceExpandTimeMs = 30000; // Tolerance expansion time (30 seconds)

    int32_t teamSize = 5;                 // Players per team
    size_t maxWaitTimeMs = 300000;         // Maximum wait time (5 minutes)

    bool enablePriority = true;            // Enable priority-based matching
    bool enableFastMatch = false;          // Enable fast matching (relaxed requirements)
};

//==============================================================================
// ELO rating system
//==============================================================================

/**
 * @brief ELO rating calculation
 *
 * Used for:
 * - Computing rating changes after a match
 * - Predicting win rates
 */
class EloRating {
public:
    /**
     * @brief Calculate the expected win rate
     * @param playerRating Player rating
     * @param opponentRating Opponent rating
     * @return Expected win rate (0.0 - 1.0)
     */
    static double expectedScore(double playerRating, double opponentRating) {
        return 1.0 / (1.0 + std::pow(10.0, (opponentRating - playerRating) / 400.0));
    }

    /**
     * @brief Calculate the new rating
     * @param playerRating Player rating
     * @param expectedScore Expected score
     * @param actualScore Actual score (1=win, 0.5=draw, 0=loss)
     * @param kFactor K-factor (default 32)
     * @return New rating
     */
    static double calculateNewRating(double playerRating,
                                      double expectedScore,
                                      double actualScore,
                                      double kFactor = 32.0) {
        return playerRating + kFactor * (actualScore - expectedScore);
    }

    /**
     * @brief Calculate new ratings in bulk (for multiplayer matches)
     */
    static std::vector<double> calculateNewRatings(
            const std::vector<double>& ratings,
            const std::vector<double>& actualScores,
            double kFactor = 32.0) {

        std::vector<double> newRatings;
        newRatings.reserve(ratings.size());

        for (size_t i = 0; i < ratings.size(); ++i) {
            double expected = 0.0;

            // Calculate the expected score
            for (size_t j = 0; j < ratings.size(); ++j) {
                if (i != j) {
                    expected += expectedScore(ratings[i], ratings[j]) /
                              static_cast<double>(ratings.size() - 1);
                }
            }

            newRatings.push_back(calculateNewRating(
                ratings[i], expected, actualScores[i], kFactor));
        }

        return newRatings;
    }

private:
    static double expectedScore(double playerRating, double opponentRating) {
        return 1.0 / (1.0 + std::pow(10.0, (opponentRating - playerRating) / 400.0));
    }
};

//==============================================================================
// Match queue (priority queue)
//==============================================================================

/**
 * @brief Match queue (ordered by priority)
 */
class MatchQueue {
public:
    /**
     * @brief Comparator (higher priority first, then longer wait time)
     */
    struct Compare {
        bool operator()(const MatchRequest& a, const MatchRequest& b) const {
            if (a.priority != b.priority) {
                return a.priority < b.priority;  // Higher priority first
            }
            return a.waitTimeMs < b.waitTimeMs;  // Longer wait first
        }
    };

    /**
     * @brief Add a request
     */
    void push(const MatchRequest& request) {
        std::lock_guard lock(mutex_);
        queue_.push(request);
        cond_.notify_one();
    }

    /**
     * @brief Pop a request
     */
    bool pop(MatchRequest& request, int64_t timeoutMs = 100) {
        std::unique_lock lock(mutex_);

        if (queue_.empty()) {
            cond_.wait_for(lock, std::chrono::milliseconds(timeoutMs));
        }

        if (queue_.empty()) {
            return false;
        }

        request = queue_.top();
        queue_.pop();
        return true;
    }

    /**
     * @brief Remove a request
     */
    bool remove(uint64_t playerId) {
        std::lock_guard lock(mutex_);

        // A priority queue has no random removal, so rebuild it
        std::vector<MatchRequest> temp;
        bool found = false;

        while (!queue_.empty()) {
            if (queue_.top().playerId == playerId) {
                found = true;
                queue_.pop();
            } else {
                temp.push_back(queue_.top());
                queue_.pop();
            }
        }

        for (const auto& req : temp) {
            queue_.push(req);
        }

        return found;
    }

    /**
     * @brief Update wait times
     */
    void updateWaitTimes(int64_t deltaMs) {
        std::lock_guard lock(mutex_);

        std::vector<MatchRequest> temp;
        while (!queue_.empty()) {
            MatchRequest req = queue_.top();
            queue_.pop();
            req.waitTimeMs += deltaMs;
            temp.push_back(req);
        }

        for (const auto& req : temp) {
            queue_.push(req);
        }
    }

    size_t size() const {
        std::lock_guard lock(mutex_);
        return queue_.size();
    }

    bool empty() const {
        std::lock_guard lock(mutex_);
        return queue_.empty();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cond_;
    std::priority_queue<MatchRequest, std::vector<MatchRequest>, Compare> queue_;
};

//==============================================================================
// Matcher
//==============================================================================

/**
 * @brief Player matcher
 */
class PlayerMatcher {
public:
    using MatchCallback = std::function<void(const MatchResult&)>;
    using TimeoutCallback = std::function<void(uint64_t)>;

    /**
     * @brief Constructor
     */
    explicit PlayerMatcher(const MatcherConfig& config = MatcherConfig{})
        : config_(config)
        , running_(false)
        , nextMatchId_(1) {

        // Set the team size according to the mode
        switch (config_.mode) {
            case MatchMode::OneVOne:
                config_.teamSize = 1;
                break;
            case MatchMode::ThreeVThree:
                config_.teamSize = 3;
                break;
            case MatchMode::FiveVFive:
                config_.teamSize = 5;
                break;
            default:
                break;
        }
    }

    ~PlayerMatcher() {
        stop();
    }

    //==========================================================================
    // Match control
    //==========================================================================

    /**
     * @brief Start the matcher
     */
    bool start() {
        if (running_.exchange(true)) {
            return true;  // Already started
        }

        workerThread_ = std::thread([this]() { matchLoop(); });
        return true;
    }

    /**
     * @brief Stop the matcher
     */
    void stop() {
        running_.store(false);
        if (workerThread_.joinable()) {
            workerThread_.join();
        }
    }

    //==========================================================================
    // Match requests
    //==========================================================================

    /**
     * @brief Add a match request
     * @param playerId Player ID
     * @param rating Rating
     * @return Match ID
     */
    uint64_t addPlayer(uint64_t playerId, int32_t rating) {
        MatchRequest request(playerId, rating);

        std::lock_guard lock(pendingMutex_);
        pending_[playerId] = request;
        matchQueue_.push(request);

        return nextMatchId_++;
    }

    /**
     * @brief Cancel matchmaking
     */
    bool cancel(uint64_t playerId) {
        std::lock_guard lock(pendingMutex_);

        if (pending_.erase(playerId) > 0) {
            matchQueue_.remove(playerId);
            return true;
        }

        return false;
    }

    //==========================================================================
    // Callback setup
    //==========================================================================

    /**
     * @brief Set the match-success callback
     */
    void setMatchCallback(MatchCallback callback) {
        matchCallback_ = std::move(callback);
    }

    /**
     * @brief Set the timeout callback
     */
    void void setTimeoutCallback(TimeoutCallback callback) {
        timeoutCallback_ = std::move(callback);
    }

private:
    //==========================================================================
    // Match loop
    //==========================================================================

    void matchLoop() {
        auto lastUpdateTime = std::chrono::steady_clock::now();

        while (running_.load()) {
            // Try to make a match
            tryMatch();

            // Update wait times
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - lastUpdateTime).count();

            if (elapsed >= 1000) {  // Update once per second
                matchQueue_.updateWaitTimes(elapsed);
                lastUpdateTime = now;

                // Check for timeouts
                checkTimeouts();
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    /**
     * @brief Try to make a match
     */
    void tryMatch() {
        // Collect candidate players
        std::vector<MatchRequest> candidates;

        {
            std::lock_guard lock(pendingMutex_);
            if (pending_.size() < config_.teamSize * 2) {
                return;  // Not enough players
            }

            candidates.reserve(pending_.size());
            for (const auto& [id, req] : pending_) {
                candidates.push_back(req);
            }
        }

        // Compute the current tolerance
        int64_t avgWaitTime = calculateAverageWaitTime(candidates);
        int32_t tolerance = calculateTolerance(avgWaitTime);

        // Try to form teams
        auto match = tryFindMatch(candidates, tolerance);

        if (match) {
            // Remove matched players from the pending list
            {
                std::lock_guard lock(pendingMutex_);
                for (uint64_t pid : match->team1) {
                    pending_.erase(pid);
                    matchQueue_.remove(pid);
                }
                for (uint64_t pid : match->team2) {
                    pending_.erase(pid);
                    matchQueue_.remove(pid);
                }
            }

            // Fire the callback
            if (matchCallback_) {
                matchCallback_(*match);
            }
        }
    }

    /**
     * @brief Find a match
     */
    std::optional<MatchResult> tryFindMatch(
            const std::vector<MatchRequest>& candidates,
            int32_t tolerance) {

        if (candidates.size() < static_cast<size_t>(config_.teamSize * 2)) {
            return std::nullopt;
        }

        // Simplified approach: sort by rating, then form teams
        std::vector<MatchRequest> sorted = candidates;
        std::sort(sorted.begin(), sorted.end(),
            [](const MatchRequest& a, const MatchRequest& b) {
                return a.rating > b.rating;
            });

        // Find the two teams with the closest ratings
        for (size_t i = 0; i + config_.teamSize * 2 <= sorted.size(); ++i) {
            int32_t team1Avg = 0;
            int32_t team2Avg = 0;

            for (size_t j = 0; j < config_.teamSize; ++j) {
                team1Avg += sorted[i + j].rating;
                team2Avg += sorted[i + config_.teamSize + j].rating;
            }

            team1Avg /= config_.teamSize;
            team2Avg /= config_.teamSize;

            int32_t diff = std::abs(team1Avg - team2Avg);

            if (diff <= tolerance) {
                // Match found
                MatchResult result;
                result.avgRatingDiff = diff;

                for (size_t j = 0; j < config_.teamSize; ++j) {
                    result.team1.push_back(sorted[i + j].playerId);
                    result.team2.push_back(sorted[i + config_.teamSize + j].playerId);
                }

                return result;
            }
        }

        return std::nullopt;
    }

    /**
     * @brief Calculate the current tolerance
     */
    int32_t calculateTolerance(int64_t avgWaitTime) const {
        int32_t tolerance = config_.initialRatingTolerance;

        // Grows linearly with wait time
        tolerance += static_cast<int32_t>(
            (config_.maxRatingTolerance - config_.initialRatingTolerance) *
            static_cast<double>(avgWaitTime) / config_.toleranceExpandTimeMs
        );

        return std::min(tolerance, config_.maxRatingTolerance);
    }

    /**
     * @brief Calculate the average wait time
     */
    int64_t calculateAverageWaitTime(const std::vector<MatchRequest>& candidates) const {
        if (candidates.empty()) {
            return 0;
        }

        int64_t sum = 0;
        for (const auto& req : candidates) {
            sum += req.waitTimeMs;
        }

        return sum / static_cast<int64_t>(candidates.size());
    }

    /**
     * @brief Check for timeouts
     */
    void checkTimeouts() {
        std::lock_guard lock(pendingMutex_);

        int64_t now = getCurrentTimeMs();
        std::vector<uint64_t> toRemove;

        for (const auto& [id, req] : pending_) {
            if (now - req.requestTime > config_.maxWaitTimeMs) {
                toRemove.push_back(id);
            }
        }

        for (uint64_t id : toRemove) {
            pending_.erase(id);
            matchQueue_.remove(id);

            if (timeoutCallback_) {
                timeoutCallback_(id);
            }
        }
    }

    static int64_t getCurrentTimeMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    MatcherConfig config_;
    MatchQueue matchQueue_;

    std::unordered_map<uint64_t, MatchRequest> pending_;
    mutable std::mutex pendingMutex_;

    std::atomic<bool> running_;
    std::thread workerThread_;

    std::atomic<uint64_t> nextMatchId_;

    MatchCallback matchCallback_;
    TimeoutCallback timeoutCallback_;
};

//==============================================================================
// Quick match (simplified version)
//==============================================================================

/**
 * @brief Quick matcher (single match, no queue)
 *
 * Intended for scenarios that need an immediate match.
 */
class QuickMatcher {
public:
    /**
     * @brief Create a match from a candidate list
     *
     * @param candidates Candidate player list
     * @param teamSize Players per team
     * @param tolerance Rating tolerance
     * @return Match result
     */
    static std::optional<MatchResult> match(
            const std::vector<MatchRequest>& candidates,
            size_t teamSize = 5,
            int32_t tolerance = 100) {

        if (candidates.size() < teamSize * 2) {
            return std::nullopt;
        }

        // Sort by rating
        std::vector<size_t> indices(candidates.size());
        for (size_t i = 0; i < candidates.size(); ++i) {
            indices[i] = i;
        }

        std::sort(indices.begin(), indices.end(),
            [&candidates](size_t a, size_t b) {
                return candidates[a].rating > candidates[b].rating;
            });

        // Try to create the closest match
        for (size_t i = 0; i + teamSize * 2 <= indices.size(); ++i) {
            int32_t team1Rating = 0;
            int32_t team2Rating = 0;

            for (size_t j = 0; j < teamSize; ++j) {
                team1Rating += candidates[indices[i + j]].rating;
                team2Rating += candidates[indices[i + teamSize + j]].rating;
            }

            int32_t diff = std::abs(team1Rating - team2Rating) / static_cast<int32_t>(teamSize);

            if (diff <= tolerance) {
                MatchResult result;
                result.avgRatingDiff = diff;

                for (size_t j = 0; j < teamSize; ++j) {
                    result.team1.push_back(candidates[indices[i + j]].playerId);
                    result.team2.push_back(candidates[indices[i + teamSize + j]].playerId);
                }

                return result;
            }
        }

        return std::nullopt;
    }

    /**
     * @brief Generate multiple matches (for tournaments)
     */
    static std::vector<MatchResult> createMatches(
            const std::vector<MatchRequest>& candidates,
            size_t teamSize = 5) {

        std::vector<MatchResult> results;
        std::vector<bool> used(candidates.size(), false);

        for (size_t i = 0; i + teamSize * 2 <= candidates.size(); ++i) {
            if (used[i]) continue;

            MatchResult result;

            for (size_t j = 0; j < teamSize * 2; ++j) {
                if (!used[i + j]) {
                    if (j < teamSize) {
                        result.team1.push_back(candidates[i + j].playerId);
                    } else {
                        result.team2.push_back(candidates[i + j].playerId);
                    }
                    used[i + j] = true;
                }
            }

            if (result.team1.size() == teamSize && result.team2.size() == teamSize) {
                results.push_back(std::move(result));
            }
        }

        return results;
    }
};

} // namespace algorithm
} // namespace apollo
