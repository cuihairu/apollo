#pragma once

#include <atomic>
#include <cassert>
#include <thread>

namespace apollo::game::core {

// Lightweight thread-ownership annotation (P0-1 "execution context"
// foundation piece).
//
// Purpose: an object declares "created and owned by thread X, only the owner
// thread may mutate it"; paired with the concurrency convergence this
// gradually downgrades "a mutex guards everything" to "single writer + assert
// validation". Convention: call bind() at construction (on the owner thread);
// call check() on mutation paths — Debug builds assert that the calling
// thread == owner; in Release builds check() compiles to nothing.
//
// Thread safety: bind() may be called exactly once, early in the object's
// lifetime (owner thread, while the object is not yet visible across
// threads); afterwards bound_ guards the single write / many reads of owner_
// with acquire/release semantics.
class ThreadAffinity {
public:
    // Bind to the current calling thread. An object may be bound only once
    // (a second bind asserts/is ignored).
    void bind() {
        if (bound_.exchange(true, std::memory_order_acq_rel)) {
            assert(false && "ThreadAffinity: double bind");
            return;
        }
        owner_ = std::this_thread::get_id();
    }

    bool is_bound() const {
        return bound_.load(std::memory_order_acquire);
    }

    bool is_owner() const {
        if (!is_bound()) {
            return true; // unbound: any thread is allowed (conservative transition period)
        }
        return owner_ == std::this_thread::get_id();
    }

    std::thread::id owner() const {
        return owner_;
    }

    // Validation on mutation/access paths; a no-op in Release builds (by
    // discipline, not runtime overhead).
    void check() const {
#ifndef NDEBUG
        assert(is_owner() && "ThreadAffinity violation: mutation from non-owner thread");
#endif
    }

private:
    std::thread::id owner_{};
    std::atomic<bool> bound_{false};
};

} // namespace apollo::game::core