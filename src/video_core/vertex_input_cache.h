// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <deque>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// What a dynamic vertex input state is built from: the format word of every attribute the draw
/// reads (0x40, the "constant" bit, for the others), the stride and divisor of every binding those
/// attributes read (0 for the others), and how many of each the device takes. Equal keys build
/// equal states. After jpkto/Lichii e7581fa9f6; v307 leaves out what no attribute reads: streams
/// kept from earlier draws made hundreds of keys for the same input layout.
struct VertexInputKey {
    static constexpr size_t MaxEntries = 32;
    static constexpr u32 UnusedAttribute = 0x40;

    std::array<u32, MaxEntries> attributes{};
    std::array<u32, MaxEntries> strides{};
    std::array<u32, MaxEntries> divisors{};
    u32 used_bindings{};
    u32 instanced{};
    u32 repacked{};
    u32 num_attributes{};
    u32 num_bindings{};

    [[nodiscard]] bool operator==(const VertexInputKey&) const = default;

    /// v311: four lanes instead of 52 multiplications one after the other, and nothing of the
    /// bindings no attribute reads (always 0).
    [[nodiscard]] u64 Hash() const noexcept {
        constexpr u64 K0 = 0x9E3779B97F4A7C15ULL;
        constexpr u64 K1 = 0xFF51AFD7ED558CCDULL;
        const auto fold = [](u64 hash) { return hash ^ (hash >> 32); };
        std::array<u64, 4> lanes{K0, K0 + 0x1111, K0 + 0x2222, K0 + 0x3333};
        static_assert(MaxEntries % 8 == 0);
        for (size_t index = 0; index < MaxEntries; index += 8) {
            for (size_t lane = 0; lane < 4; ++lane) {
                const size_t i = index + lane * 2;
                const u64 value = u64{attributes[i]} | (u64{attributes[i + 1]} << 32);
                lanes[lane] = fold((lanes[lane] ^ value) * K1);
            }
        }
        u64 hash = (u64{num_attributes} << 32) | num_bindings;
        const auto mix = [&](u64 value) { hash = fold((hash ^ value) * K1); };
        mix(lanes[0]);
        mix(lanes[1]);
        mix(lanes[2]);
        mix(lanes[3]);
        mix(u64{instanced} | (u64{repacked} << 32));
        mix(used_bindings);
        for (u32 bits = used_bindings; bits != 0; bits &= bits - 1) {
            const auto binding = static_cast<size_t>(std::countr_zero(bits));
            mix(u64{strides[binding]} | (u64{divisors[binding]} << 32));
        }
        return hash;
    }
};

/// Built vertex input states by their keys. Entries never move nor go away (the recorded commands
/// keep plain pointers to them) until Clear().
/// v311: the 64-bit hash stands for the key (some hundreds of them): comparing the 400 bytes, a
/// node of a hash map and its bucket were ten cache misses for each new layout of a draw.
template <typename State>
class VertexInputCache {
public:
    VertexInputCache() : slots(InitialSlots) {}

    /// The state for `key`, or a new empty one (`is_new`) for the caller to fill.
    [[nodiscard]] State& FindOrInsert(const VertexInputKey& key, bool& is_new) {
        const u64 hash = key.Hash() | 1; // A free slot has hash 0
        const Slot* const slot = Find(hash);
        is_new = slot->hash == 0;
        if (!is_new) [[likely]] {
            return *slot->state;
        }
        State& state = entries.emplace_back();
        if (entries.size() * 2 > slots.size()) {
            std::vector<Slot> old(slots.size() * 2);
            old.swap(slots);
            for (const Slot& kept : old) {
                if (kept.hash != 0) {
                    *Find(kept.hash) = kept;
                }
            }
        }
        *Find(hash) = Slot{.hash = hash, .state = &state};
        return state;
    }

    [[nodiscard]] size_t Size() const noexcept {
        return entries.size();
    }

    /// Only once no recorded command can still read an entry.
    void Clear() {
        slots.assign(InitialSlots, Slot{});
        entries.clear();
    }

private:
    static constexpr size_t InitialSlots = 1024;

    struct Slot {
        u64 hash{};
        State* state{};
    };

    /// The slot of `hash`, or the free one it goes to.
    [[nodiscard]] Slot* Find(u64 hash) noexcept {
        const size_t mask = slots.size() - 1;
        size_t index = static_cast<size_t>(hash >> 20) & mask;
        while (slots[index].hash != 0 && slots[index].hash != hash) {
            index = (index + 1) & mask;
        }
        return &slots[index];
    }

    std::deque<State> entries;
    std::vector<Slot> slots; ///< A power of two of them, at most half in use
};

} // namespace VideoCommon
