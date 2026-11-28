#pragma once

#include <vector>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <future>
#include <functional>
#include <memory>
#include <atomic>
#include <type_traits>

namespace apollo {

/// Thread pool
class ThreadPool {
public:
    /// Construct a thread pool
    /// @param numThreads thread count; 0 means use the hardware thread count
    explicit ThreadPool(size_t numThreads = 0);

    /// Destructor; waits for all tasks to complete
    ~ThreadPool();

    /// Copying forbidden
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    /// Submit a task
    template<typename F, typename... Args>
    auto Submit(F&& f, Args&&... args)
        -> std::future<std::invoke_result_t<F, Args...>>;

    /// Thread count
    size_t GetThreadCount() const { return threads_.size(); }

    /// Pending task count
    size_t GetPendingTaskCount() const;

    /// Wait for all tasks to complete
    void WaitForAllTasks();

    /// Stop the pool (returns immediately, without waiting for tasks to finish)
    void Stop();

private:
    void WorkerThread();

    std::vector<std::thread> threads_;                   // worker threads
    std::queue<std::function<void()>> tasks_;           // task queue
    mutable std::mutex queueMutex_;                     // queue mutex
    std::condition_variable condition_;                 // condition variable
    std::atomic<bool> stop_{false};                     // stop flag
    std::atomic<size_t> activeThreads_{0};              // active thread count
    std::condition_variable finished_;                  // task-finished condition variable
};

template<typename F, typename... Args>
auto ThreadPool::Submit(F&& f, Args&&... args)
    -> std::future<std::invoke_result_t<F, Args...>> {

    using ReturnType = std::invoke_result_t<F, Args...>;

    auto task = std::make_shared<std::packaged_task<ReturnType()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)
    );

    std::future<ReturnType> result = task->get_future();

    {
        std::unique_lock<std::mutex> lock(queueMutex_);

        if (stop_) {
            throw std::runtime_error("ThreadPool is stopped");
        }

        tasks_.emplace([task]() { (*task)(); });
    }

    condition_.notify_one();
    return result;
}

}  // namespace apollo
