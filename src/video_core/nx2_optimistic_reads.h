// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

#include "common/nx2_like_ocarina.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "common/settings.h"

namespace VideoCommon {

/// Guest reads of memory the GPU wrote, answered without waiting for the GPU where waiting never
/// changed what was read.
///
/// The first read of a page of GPU-written memory waited until the GPU had finished everything it
/// was given: 5 to 20 ms, up to 8 times a second while the player moves through Ocarina of Time.
/// 750 of 800 such reads found the bytes the game's own processor had put there: headers of
/// particle and effect buffers, which their compute programs are given as a whole but don't write.
/// The later reads of a page never wait: they rely on the copies made at every fence.
///
/// Memory is judged in blocks of 64 MiB. In a block whose first reads all found the same bytes
/// after the wait as before, the next ones don't wait; the copy of the GPU's data is made at the
/// next fence, as for the page's later reads. One read in 64 still waits and is compared: after one
/// difference, reads of the block always wait. (The data a fence brings later says nothing: the GPU
/// writes most of these bytes after the game has read them.)
///
/// What was learnt is kept in the title's shader folder: the first read of each block waited for the
/// GPU to end the loading of an area, 138 + 55 + 55 ms at each start of the game. The checks go on.
///
/// EDEN_NX2_OPTIMISTIC_READS: Ocarina of Time unless 0, every title with 1.
class OptimisticReads {
public:
    static constexpr u64 MaxSize = 16;

    [[nodiscard]] static bool Enabled() {
        static const int forced = [] {
            const char* const value = std::getenv("EDEN_NX2_OPTIMISTIC_READS");
            return value == nullptr ? -1 : value[0] != '0' ? 1 : 0;
        }();
        return forced >= 0 ? forced == 1
                           : Common::Nx2LikeOcarina::Has(Common::Nx2LikeOcarina::OptimisticReads);
    }

    [[nodiscard]] static bool MayGuess(DAddr address, u64 size) {
        if (size > MaxSize) {
            return false;
        }
        auto& block = BlockOf(address);
        s32 seen = block.load(std::memory_order_relaxed);
        if (seen < Lessons) {
            return false;
        }
        seen = block.fetch_add(1, std::memory_order_relaxed) + 1;
        if (seen >= Lessons + CheckEvery) {
            block.store(Lessons, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    /// A read that waited: whether the bytes were others than before the wait.
    static void Learn(DAddr address, bool changed) {
        auto& block = BlockOf(address);
        if (changed) {
            const s32 before = block.exchange(Never, std::memory_order_relaxed);
            if (before >= Lessons) {
                LOG_INFO(HW_GPU, "Reads of GPU-written memory around {:#x} wait again", address);
            }
            if (before != Never) {
                Save();
            }
            return;
        }
        s32 seen = block.load(std::memory_order_relaxed);
        while (seen >= 0 && seen < Lessons &&
               !block.compare_exchange_weak(seen, seen + 1, std::memory_order_relaxed)) {
        }
        if (seen == Lessons - 1) {
            Save();
        }
    }

    /// Takes over what earlier sessions of the title learnt, and keeps the file up to date.
    static void Open(const std::filesystem::path& path) {
        std::scoped_lock lock{FileMutex()};
        FilePath() = path;
        for (auto& block : Blocks()) {
            block.store(0, std::memory_order_relaxed);
        }
        std::ifstream in(path);
        std::string magic;
        if (!(in >> magic) || magic != "EGLREADS1") {
            return;
        }
        size_t index = 0, same = 0, never = 0;
        for (s32 state = 0; in >> index >> state;) {
            if (index < Blocks().size()) {
                Blocks()[index].store(state > 0 ? Lessons : Never, std::memory_order_relaxed);
                ++(state > 0 ? same : never);
            }
        }
        LOG_INFO(HW_GPU,
                 "Reads of GPU-written memory: {} blocks known not to need the GPU, {} that do",
                 same, never);
    }

private:
    static constexpr s32 Lessons = 12;
    static constexpr s32 CheckEvery = 64;
    static constexpr s32 Never = -1;
    static constexpr u32 BlockBits = 26;

    static std::array<std::atomic<s32>, 4096>& Blocks() {
        static std::array<std::atomic<s32>, 4096> blocks{};
        return blocks;
    }
    static std::atomic<s32>& BlockOf(DAddr address) {
        return Blocks()[(address >> BlockBits) % Blocks().size()];
    }
    static std::mutex& FileMutex() {
        static std::mutex mutex;
        return mutex;
    }
    static std::filesystem::path& FilePath() {
        static std::filesystem::path path;
        return path;
    }
    /// Rare: when a block is decided.
    static void Save() {
        std::scoped_lock lock{FileMutex()};
        if (FilePath().empty()) {
            return;
        }
        std::ofstream out(FilePath(), std::ios::trunc);
        out << "EGLREADS1\n";
        for (size_t index = 0; index < Blocks().size(); ++index) {
            const s32 state = Blocks()[index].load(std::memory_order_relaxed);
            if (state == Never || state >= Lessons) {
                out << index << ' ' << (state == Never ? -1 : 1) << '\n';
            }
        }
    }
};

} // namespace VideoCommon
