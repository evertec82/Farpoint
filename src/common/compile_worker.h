// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace Common {

// Multi-threaded worker pool with a bounded queue for asynchronous pipeline compilation.
class CompileWorker {
public:
    explicit CompileWorker(unsigned thread_count = 0) {
        if (thread_count == 0) {
            const unsigned hw = std::thread::hardware_concurrency();
            thread_count = std::clamp(hw / 2u, 2u, 6u);
        }
        workers.reserve(thread_count);
        for (unsigned i = 0; i < thread_count; ++i) {
            workers.emplace_back([this] { Run(); });
        }
    }
    ~CompileWorker() {
        {
            std::lock_guard lock{mutex};
            stopping = true;
        }
        changed.notify_all();
        for (auto& w : workers) {
            if (w.joinable()) {
                w.join(); // Drain before the device/cache and snapshots are destroyed.
            }
        }
    }

    template <typename F>
    auto Submit(F&& function) {
        using Result = std::invoke_result_t<F>;
        auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<F>(function));
        auto result = task->get_future();
        {
            std::unique_lock lock{mutex};
            changed.wait(lock, [this] { return tasks.size() < 128; });
            tasks.emplace_back([task] { (*task)(); });
        }
        changed.notify_all();
        return result;
    }

    void WaitIdle() {
        std::unique_lock lock{mutex};
        changed.wait(lock, [this] { return tasks.empty() && active_count == 0; });
    }

private:
    void Run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock{mutex};
                changed.wait(lock, [this] { return stopping || !tasks.empty(); });
                if (tasks.empty()) {
                    return;
                }
                ++active_count;
                task = std::move(tasks.front());
                tasks.pop_front();
            }
            changed.notify_all();
            task(); // packaged_task transports failures to the bind wait.
            task = {};
            {
                std::lock_guard lock{mutex};
                --active_count;
            }
            changed.notify_all();
        }
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> tasks;
    unsigned active_count{};
    bool stopping{};
    std::vector<std::thread> workers;
};

} // namespace Common
