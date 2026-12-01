#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>

// One consumer arms the wakeup before checking for work. The producer
// publishes work (or a stop request) before calling notify().
class KzIdleWake
{
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::atomic<bool> armed_{false};
    std::mutex mutex_;
    std::condition_variable ready_;

public:
    void notify()
    {
        // The exchange pairs with the consumer's exchange. Either it sees
        // an armed waiter here, or the waiter acquires the publication before
        // checking its predicate.
        if (armed_.exchange(false, std::memory_order_acq_rel))
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ready_.notify_one();
        }
    }

    template<class Predicate>
    void wait(Predicate ready)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        armed_.exchange(true, std::memory_order_acq_rel);
        ready_.wait(lock, std::move(ready));
        // Acquire any publication that raced with the last predicate check.
        armed_.exchange(false, std::memory_order_acq_rel);
    }
};

template<class Queue, class Item>
bool kz_enqueue_and_wake(Queue& queue, std::mutex& mutex, std::condition_variable& ready, Item&& item)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!queue.try_push(std::forward<Item>(item))) return false;
    }
    ready.notify_one();
    return true;
}
