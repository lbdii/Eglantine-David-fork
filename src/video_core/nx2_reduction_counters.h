// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace Tegra {

// EDEN_NX2_PREDICT_QMD (Mario Kart World): semaphore words advanced by QMD ADD reductions. The
// front adds each payload it queues; the back adds it to `applied` right before it writes the
// word (after the dispatch's fence). A word read at M, then `applied` read at A, holds every
// increment counted in A at most, so the word will reach M + (queued - A) or more once the
// queued ones land: enough to meet a GEQ acquire without waiting for them.
class Nx2ReductionCounters {
public:
    static Nx2ReductionCounters& Get() {
        static Nx2ReductionCounters instance;
        return instance;
    }

    void Queue(std::uint64_t device, std::uint32_t payload) {
        std::scoped_lock lock{mutex};
        if (words.size() >= 4096 && !words.contains(device)) {
            return;
        }
        words[device].queued += payload;
    }

    /// Back, before writing the reduced value.
    void Applied(std::uint64_t device, std::uint32_t payload) {
        std::scoped_lock lock{mutex};
        if (const auto it = words.find(device); it != words.end()) {
            it->second.applied += payload;
        }
    }

    /// The value the word will reach at least, given `read` (it reads the word now).
    template <typename Read>
    std::optional<std::uint64_t> LowerBound(std::uint64_t device, Read&& read) {
        std::scoped_lock lock{mutex};
        const auto it = words.find(device);
        if (it == words.end()) {
            return std::nullopt;
        }
        // Under the lock: no increment lands between the read and `applied`.
        const std::uint64_t word = read();
        const auto& entry = it->second;
        if (entry.applied > entry.queued) {
            return std::nullopt;
        }
        return word + (entry.queued - entry.applied);
    }

private:
    struct Entry {
        std::uint64_t queued{};
        std::uint64_t applied{};
    };
    std::mutex mutex;
    std::unordered_map<std::uint64_t, Entry> words;
};

} // namespace Tegra
