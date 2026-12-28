// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>

#include <algorithm>
#include <array>
#include <deque>
#include <optional>

#include "common/common_types.h"
#include "video_core/nx2_front_options.h"

namespace VideoCommon {

/// What the entries the split GPU thread's front queued may write to guest memory, so a read on
/// the front (MME DMA) waits only for the queued work it depends on. Positions are ring positions
/// just past an entry: the back has run the entry once it consumed that far.
class SplitWriteTracker {
public:
    enum class Effect : u8 {
        Unknown, ///< May write guest memory anywhere at once
        None,    ///< Writes no guest memory, or only the ranges noted with Write
        Gpu,     ///< Draws, dispatches and copies with destinations not known to the front
        /// Only draws whose exact programs the back proved write no guest memory
        /// (Nx2Perf MacroReadWriterSet, Tegra::Nx2IsNonWriterDraw)
        Draw,
        /// v313: Unknown, but data and never a semaphore word: uploads, the calls of a forwarded
        /// macro, the end of a frame. Relaxed acquires pass them (Ocarina of Time).
        Data,
    };

    /// What a noted write stores: constant buffer data the front queued (its words are known to
    /// the front) or anything else.
    enum class WriteKind : u8 {
        Other,
        ConstantBuffer,
    };

    /// The effect of an entry that does both.
    [[nodiscard]] static constexpr Effect Combine(Effect a, Effect b) {
        if (a == Effect::Unknown || b == Effect::Unknown) {
            return Effect::Unknown;
        }
        if (a == Effect::Data || b == Effect::Data) {
            return Effect::Data;
        }
        if (a == Effect::Gpu || b == Effect::Gpu) {
            return Effect::Gpu;
        }
        return a == Effect::Draw || b == Effect::Draw ? Effect::Draw : Effect::None;
    }

    /// More pending ranges than this collapse into one unknown write.
    static constexpr size_t MaxWrites = 2048;

    struct KnownRelease {
        u64 address;
        u64 position;
        u32 value;
        bool at_least{}; ///< A max release: the word will hold `value` or more (GEQ acquires)
    };

    NX2_FRONT_INLINE void Entry(Effect effect, u64 end) {
        if (effect == Effect::Unknown) {
            unknown = end;
            opaque = end;
        } else if (effect == Effect::Data) {
            unknown = end;
        } else if (effect == Effect::Gpu) {
            gpu = end;
            writer = end;
        } else if (effect == Effect::Draw) {
            gpu = end;
            if (draw_epochs.empty() || draw_epochs.back().epoch != entry_epoch) {
                draw_epochs.push_back({end, entry_epoch});
            } else {
                draw_epochs.back().position = end;
            }
        }
        entry_epoch = 0;
    }

    /// The next entry's draws were classified with the program epoch `epoch`
    /// (Tegra::g_nx2_code_epoch). Without it a Draw entry never validates (DrawsValid).
    void DrawEpoch(u64 epoch) {
        entry_epoch = entry_epoch == 0 ? epoch : (std::min)(entry_epoch, epoch);
    }

    /// The entry that ends at `end` writes the guest memory in [begin, end_address). Ends never
    /// decrease. A write next to or over the previous one joins it (conservative: the joined
    /// range retires with the later write; one that mixes kinds is Other).
    /// `exact` (a semaphore or report): never joined with a neighbour, whose later position would
    /// hold back the acquires of this one.
    void Write(u64 begin, u64 end_address, u64 end, WriteKind kind = WriteKind::Other,
               bool exact = false) {
        if (begin >= end_address) {
            return;
        }
        while (!releases.empty() && releases.back().position == end) {
            releases.pop_back();
        }
        for (u64 page = begin >> PageBits; page <= (end_address - 1) >> PageBits; ++page) {
            page_writes[page % page_writes.size()] = end;
        }
        if (!writes.empty()) {
            PendingWrite& last = writes.back();
            const bool joins = exact || last.exact
                                   ? begin == last.begin && end_address == last.end
                                   : begin <= last.end && last.begin <= end_address;
            if (joins) {
                last.begin = (std::min)(last.begin, begin);
                last.end = (std::max)(last.end, end_address);
                last.position = end;
                if (last.kind != kind) {
                    last.kind = WriteKind::Other;
                }
                return;
            }
        }
        if (writes.size() >= MaxWrites) {
            unknown = (std::max)(unknown, end);
            opaque = unknown;
            writes.clear();
            return;
        }
        writes.push_back({begin, end_address, end, kind, exact});
    }

    void Release(u64 address, u64 position, u32 value, bool at_least = false) {
        if (releases.size() == MaxWrites) {
            releases.pop_front();
        }
        releases.push_back({address, position, value, at_least});
    }

    /// Only a pending, exact word with no later possible writer can supply an acquire.
    /// The caller checks skipped draw proofs and outstanding deferred results. `relaxed`: draws,
    /// dispatches and Effect::Data entries write no semaphore.
    [[nodiscard]] std::optional<KnownRelease> ReleaseTo(u64 address, u64 consumed, bool writer_set,
                                                       bool relaxed = false) const {
        const u64 begin = address & ~u64{0xf};
        if (relaxed) {
            for (auto it = releases.rbegin(); it != releases.rend() && it->position > consumed;
                 ++it) {
                if (it->address == address) {
                    return SemaphoreTarget(address, address + 4) > it->position
                               ? std::nullopt
                               : std::optional<KnownRelease>{*it};
                }
            }
            return std::nullopt;
        }
        const u64 target = writer_set ? WriterReadTarget(begin, begin + 16)
                                      : ReadTarget(begin, begin + 16);
        for (auto it = releases.rbegin(); it != releases.rend(); ++it) {
            if (it->position <= consumed) {
                break;
            }
            if (it->address == address) {
                if (target > it->position || unknown >= it->position ||
                    (!writer_set && gpu > it->position)) {
                    return std::nullopt;
                }
                return *it;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] u64 UnknownEnd() const { return unknown; }
    [[nodiscard]] u64 OpaqueEnd() const { return opaque; }
    [[nodiscard]] u64 WriterEnd() const { return writer; }
    [[nodiscard]] u64 GpuEnd() const { return gpu; }
    [[nodiscard]] bool HasReleaseTo(u64 address, u64 consumed) const {
        for (auto it = releases.rbegin(); it != releases.rend(); ++it) {
            if (it->position <= consumed) break;
            if (it->address == address) return true;
        }
        return false;
    }

    /// Drops the writes the back has run (it consumed `consumed` words).
    void Retire(u64 consumed) {
        while (!releases.empty() && releases.front().position <= consumed) {
            releases.pop_front();
        }
        while (!writes.empty() && writes.front().position <= consumed) {
            writes.pop_front();
        }
        while (!draw_epochs.empty() && draw_epochs.front().position <= consumed) {
            draw_epochs.pop_front();
        }
    }

    /// The position the back must pass for the noted writes to [begin, end) to be done, or 0.
    [[nodiscard]] u64 LastWriteTo(u64 begin, u64 end) const {
        // The oldest write still pending is newer than any to these pages (or pages that share
        // their entries): nothing to look for among the thousands of constant buffer words.
        if (writes.empty() || PageWrite(begin, end) < writes.front().position) {
            return 0;
        }
        // Positions grow towards the back: the newest overlap is the latest.
        for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
            if (it->begin < end && begin < it->end) {
                return it->position;
            }
        }
        return 0;
    }

    /// Diagnostics: the noted writes to [begin, end) past `consumed`, newest first.
    template <typename Func>
    void ForEachWriteTo(u64 begin, u64 end, u64 consumed, Func&& func) const {
        for (auto it = writes.rbegin(); it != writes.rend() && it->position > consumed; ++it) {
            if (it->begin < end && begin < it->end) {
                func(it->begin, it->end, it->position, it->kind);
            }
        }
    }

    /// LastWriteTo for the noted writes of `kind` only.
    [[nodiscard]] u64 LastWriteTo(u64 begin, u64 end, WriteKind kind) const {
        for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
            if (it->kind == kind && it->begin < end && begin < it->end) {
                return it->position;
            }
        }
        return 0;
    }

    /// The position the back must pass for every unlocalized writer and the noted writes to
    /// [begin, end) to execute. Consumption does not imply completion of deferred fence writes.
    [[nodiscard]] u64 ReadTarget(u64 begin, u64 end) const {
        return (std::max)({unknown, gpu, LastWriteTo(begin, end)});
    }

    /// The position the back must pass for every entry that may write a semaphore word in
    /// [begin, end), where draws, dispatches and Effect::Data entries never do.
    [[nodiscard]] u64 SemaphoreTarget(u64 begin, u64 end) const {
        return (std::max)(opaque, LastWriteTo(begin, end));
    }

    /// ReadTarget without the draws the back proved write no memory (Effect::Draw): every
    /// unknown write, every writer (Effect::Gpu) and the noted writes to [begin, end). Valid only
    /// while DrawsValid holds for the draws it skips.
    [[nodiscard]] u64 WriterReadTarget(u64 begin, u64 end) const {
        return (std::max)({unknown, writer, LastWriteTo(begin, end)});
    }

    /// Whether every Effect::Draw entry past `consumed` was classified with `epoch`, so the
    /// program proofs they relied on still hold.
    [[nodiscard]] bool DrawsValid(u64 consumed, u64 epoch) const {
        for (const EpochRecord& record : draw_epochs) {
            if (record.position > consumed && record.epoch != epoch) {
                return false;
            }
        }
        return true;
    }

    /// Whether a noted write past `consumed` and up to `limit` has a range `touches(begin, end)`.
    template <typename Pred>
    [[nodiscard]] bool AnyPendingWrite(u64 consumed, u64 limit, Pred&& touches) const {
        for (const PendingWrite& write : writes) {
            if (write.position > limit) {
                break;
            }
            if (write.position > consumed && touches(write.begin, write.end)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] u64 LastWriter() const {
        return writer;
    }
    [[nodiscard]] u64 LastUnknown() const {
        return unknown;
    }
    [[nodiscard]] u64 LastGpu() const {
        return gpu;
    }
    void Reset() {
        writes.clear();
        releases.clear();
        draw_epochs.clear();
        unknown = 0;
        opaque = 0;
        gpu = 0;
        writer = 0;
        entry_epoch = 0;
        page_writes.fill(0);
    }

private:
    struct PendingWrite {
        u64 begin;
        u64 end;
        u64 position;
        WriteKind kind;
        bool exact;
    };
    struct EpochRecord {
        u64 position; ///< Just past the newest Draw entry classified with `epoch`
        u64 epoch;
    };
    static constexpr u64 PageBits = 12;
    /// Newest position of a noted write to one of the pages that share an entry.
    std::array<u64, 4096> page_writes{};
    [[nodiscard]] u64 PageWrite(u64 begin, u64 end) const {
        u64 newest = 0;
        for (u64 page = begin >> PageBits; page <= (end - 1) >> PageBits; ++page) {
            newest = (std::max)(newest, page_writes[page % page_writes.size()]);
        }
        return newest;
    }
    std::deque<PendingWrite> writes;
    std::deque<KnownRelease> releases;
    std::deque<EpochRecord> draw_epochs;
    u64 unknown{};
    u64 opaque{}; ///< The unknown entries that could write a semaphore too
    u64 gpu{};    ///< Past the newest entry that draws, dispatches or copies (Gpu or Draw)
    u64 writer{}; ///< Past the newest Gpu entry: the ones that can write guest memory
    u64 entry_epoch{};

public:
    /// EDEN_NX2_ACQUIRE_STATS: what the newest Unknown / Gpu entry was (diagnostics only).
    struct Tag {
        const void* engine{};
        u64 word{};  ///< Ring word bits 0-23 (kind, flags, method)
        u64 thunk{}; ///< Call entries: the thunk
    };
    Tag unknown_tag{};
    Tag writer_tag{};
};

} // namespace VideoCommon
