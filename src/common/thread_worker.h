// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <queue>

#include "common/common_types.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "common/unique_function.h"

namespace Common {

template <class StateType = void>
class StatefulThreadWorker {
    static constexpr bool with_state = !std::is_same_v<StateType, void>;

    struct DummyCallable {
        int operator()() const noexcept {
            return 0;
        }
    };

    using Task =
        std::conditional_t<with_state, UniqueFunction<void, StateType*>, UniqueFunction<void>>;
    using StateMaker = std::conditional_t<with_state, std::function<StateType()>, DummyCallable>;

public:
    explicit StatefulThreadWorker(size_t num_workers, std::string name, StateMaker func = {},
                                  ThreadPlacement placement = ThreadPlacement::Default)
        : workers_queued{num_workers}, thread_name{std::move(name)} {
        const auto lambda = [this, func, placement](std::stop_token stop_token, size_t index) {
            Common::SetCurrentThreadName(thread_name.c_str());
            if (placement != ThreadPlacement::Default) {
                Common::SetCurrentThreadPriority(ThreadPriority::Low);
            }
            switch (placement) {
            case ThreadPlacement::Efficiency:
                Common::SetCurrentThreadToEfficiencyCores();
                break;
            case ThreadPlacement::Background:
                Common::SetCurrentThreadToBackgroundWork();
                break;
            default:
                Common::SetCurrentThreadToAllCores();
                break;
            }
            {
                [[maybe_unused]] std::conditional_t<with_state, StateType, int> state{func()};
                while (!stop_token.stop_requested()) {
                    Task task;
                    {
                        std::unique_lock lock{queue_mutex};
                        if (requests.empty()) {
                            wait_condition.notify_all();
                        }
                        condition.wait(lock, stop_token, [this, index] {
                            return !requests.empty() &&
                                   (index >= reserved_workers ||
                                    requests.begin()->first <= reserved_cost);
                        });
                        if (stop_token.stop_requested()) {
                            break;
                        }
                        task = TakeFirst();
                    }
                    if constexpr (with_state) {
                        task(&state);
                    } else {
                        task();
                    }
                    ++work_done;
                }
            }
            {
                std::scoped_lock lock{queue_mutex};
                ++workers_stopped;
            }
            wait_condition.notify_all();
        };
        threads.reserve(num_workers);
        for (size_t i = 0; i < num_workers; ++i) {
            threads.emplace_back(lambda, i);
        }
    }

    StatefulThreadWorker& operator=(const StatefulThreadWorker&) = delete;
    StatefulThreadWorker(const StatefulThreadWorker&) = delete;

    StatefulThreadWorker& operator=(StatefulThreadWorker&&) = delete;
    StatefulThreadWorker(StatefulThreadWorker&&) = delete;

    /// Cheaper tasks run first, those of the same cost in the order they came.
    void QueueWork(Task work, u32 cost = 0, const void* id = nullptr) {
        bool reserved{};
        {
            std::unique_lock lock{queue_mutex};
            requests.emplace(cost, Request{std::move(work), id});
            ++work_scheduled;
            reserved = reserved_workers != 0;
        }
        if (reserved) {
            // The one woken might not be allowed to take it.
            condition.notify_all();
        } else {
            condition.notify_one();
        }
    }

    /// Gives a task still queued another cost. `id` is only compared, so it may be gone.
    void ChangeCost(const void* id, u32 cost) {
        {
            std::scoped_lock lock{queue_mutex};
            for (auto it = requests.begin(); it != requests.end(); ++it) {
                if (it->second.id == id) {
                    auto node = requests.extract(it);
                    node.key() = cost;
                    requests.insert(std::move(node));
                    break;
                }
            }
        }
        condition.notify_all();
    }

    /// The first `count` threads take only tasks that cost at most `max_cost`: short tasks don't
    /// wait until one of several long ones ends.
    void ReserveForCheap(size_t count, u32 max_cost) {
        {
            std::scoped_lock lock{queue_mutex};
            reserved_workers = count;
            reserved_cost = max_cost;
        }
        condition.notify_all();
    }

    void WaitForRequests(std::stop_token stop_token = {}) {
        std::stop_callback callback(stop_token, [this] {
            for (auto& thread : threads) {
                thread.request_stop();
            }
        });
        std::unique_lock lock{queue_mutex};
        wait_condition.wait(lock, [this] {
            return workers_stopped >= workers_queued || work_done >= work_scheduled;
        });
    }

    /// Tasks queued or running.
    [[nodiscard]] size_t PendingWork() const noexcept {
        return work_scheduled.load(std::memory_order_relaxed) -
               work_done.load(std::memory_order_relaxed);
    }

    /// Runs one queued task on the calling thread, if there is one: for a thread that would
    /// otherwise idle until other work finishes. Stateless workers only.
    bool TryRunOne() {
        static_assert(!with_state, "TryRunOne has no state to give the task");
        Task task;
        {
            std::scoped_lock lock{queue_mutex};
            if (requests.empty()) {
                return false;
            }
            task = TakeFirst();
        }
        task();
        ++work_done;
        wait_condition.notify_all();
        return true;
    }

    // Drops tasks no worker has started. Running tasks still finish.
    void ClearRequests() {
        std::scoped_lock lock{queue_mutex};
        work_scheduled -= requests.size();
        requests.clear();
    }

private:
    Task TakeFirst() {
        Task task{std::move(requests.begin()->second.task)};
        requests.erase(requests.begin());
        return task;
    }

    struct Request {
        Task task;
        const void* id{};
    };
    std::multimap<u32, Request> requests; ///< By cost
    size_t reserved_workers{};
    u32 reserved_cost{};
    std::mutex queue_mutex;
    std::condition_variable_any condition;
    std::condition_variable wait_condition;
    std::atomic<size_t> work_scheduled{};
    std::atomic<size_t> work_done{};
    std::atomic<size_t> workers_stopped{};
    std::atomic<size_t> workers_queued{};
    std::string thread_name;
    std::vector<std::jthread> threads;
};

using ThreadWorker = StatefulThreadWorker<>;

} // namespace Common
