#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace leviskull {

// Each provider has its own bounded queue and cache. The server thread never performs HTTP or decoding.
template <typename Provider> class LookupWorker {
public:
    using Key    = typename Provider::Key;
    using Result = typename Provider::Result;
    using Load   = std::function<Result(const Key&, std::stop_token)>;

    struct Completion {
        Key                           key;
        std::shared_ptr<const Result> result;
    };

    explicit LookupWorker(Load load = Provider::load)
        : mThread([this, load = std::move(load)](std::stop_token stop) { run(stop, load); }) {}

    [[nodiscard]] bool submit(const Key& key) {
        const std::scoped_lock lock(mMutex);
        if (mPending.contains(key)) {
            return true;
        }
        if (mPending.size() >= 8) {
            return false;
        }
        const auto pending = mPending.insert(key).first;
        try {
            mQueue.push_back({key, Clock::now()});
        } catch (...) {
            mPending.erase(pending);
            throw;
        }
        mWake.notify_one();
        return true;
    }

    [[nodiscard]] std::vector<Completion> takeCompleted() {
        const std::scoped_lock lock(mMutex);
        for (const auto& item : mCompleted) {
            mPending.erase(item.key);
        }
        return std::exchange(mCompleted, {});
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Job {
        Key               key;
        Clock::time_point queued_at;
    };

    void run(std::stop_token stop, const Load& load) {
        struct Cached {
            std::shared_ptr<const Result> result;
            Clock::time_point             expires;
        };
        std::map<Key, Cached> cache;
        const auto            unavailable = std::make_shared<const Result>(Provider::unavailable);
        while (!stop.stop_requested()) {
            std::unique_lock lock(mMutex);
            if (!mWake.wait(lock, stop, [this] { return !mQueue.empty(); }) || stop.stop_requested()) {
                return;
            }
            auto [key, queued_at] = std::move(mQueue.front());
            mQueue.pop_front();
            lock.unlock();

            const auto now    = Clock::now();
            auto       result = unavailable;
            if (const auto it = cache.find(key); it != cache.end() && it->second.expires > now) {
                result = it->second.result;
            } else if (now - queued_at < Provider::queue_age) {
                try {
                    result = std::make_shared<const Result>(load(key, stop));
                } catch (const std::exception&) {
                    result = unavailable;
                }
                if (stop.stop_requested()) {
                    return;
                }
                if (!cache.contains(key) && cache.size() >= 64) {
                    const auto oldest =
                        std::ranges::min_element(cache, {}, [](const auto& entry) { return entry.second.expires; });
                    cache.erase(oldest);
                }
                cache.insert_or_assign(key, Cached{result, Clock::now() + Provider::lifetime(key, *result)});
            }

            lock.lock();
            mCompleted.push_back({std::move(key), std::move(result)});
        }
    }

    std::mutex                  mMutex;
    std::condition_variable_any mWake;
    std::deque<Job>             mQueue;
    std::set<Key>               mPending;
    std::vector<Completion>     mCompleted;
    std::jthread                mThread; // Stops and joins before the other members are destroyed.
};

} // namespace leviskull
