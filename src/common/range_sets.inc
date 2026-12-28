// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include <boost/icl/interval.hpp>
#include <boost/icl/interval_base_set.hpp>
#include <boost/icl/interval_map.hpp>
#include <boost/icl/interval_set.hpp>
#include <boost/icl/split_interval_map.hpp>
#include <boost/pool/pool.hpp>
#include <boost/pool/pool_alloc.hpp>
#include <boost/pool/poolfwd.hpp>

#include "common/range_sets.h"

namespace Common {

namespace {
template <class T>
using RangeSetsAllocator =
    boost::fast_pool_allocator<T, boost::default_user_allocator_new_delete,
                               boost::details::pool::default_mutex, 1024, 2048>;
}

// Sorted, disjoint, non-touching ranges, in small blocks. The buffer cache looks these up tens of
// thousands of times a frame and most lookups miss. One array was enough for Ocarina of Time (~200
// ranges), but Donkey Kong Bananza holds so many that the moves of an erase took 28 % of the GPU
// back thread: a change now moves one block only.
template <typename AddressType>
struct RangeSet<AddressType>::RangeSetImpl {
    struct Range {
        AddressType lower;
        AddressType upper;
    };
    using Block = std::vector<Range>;
    using Pairs = std::vector<std::pair<AddressType, AddressType>>;

    static constexpr size_t MaxBlock = 128;
    static constexpr size_t FillBlock = 96;

    /// A range: its block, and its place there. The end is {number of blocks, 0}.
    struct Place {
        size_t block;
        size_t index;
        bool operator==(const Place&) const = default;
    };

    /// The first range whose end is after `address` (or_at: after or at it).
    template <bool or_at>
    Place FirstEnding(AddressType address) const {
        const auto before = [address](AddressType upper) {
            return or_at ? upper < address : upper <= address;
        };
        const size_t block = static_cast<size_t>(
            std::partition_point(m_ends.begin(), m_ends.end(), before) - m_ends.begin());
        if (block == m_blocks.size()) {
            return {block, 0};
        }
        const Block& in = m_blocks[block];
        const auto it = std::partition_point(
            in.begin(), in.end(), [&before](const Range& range) { return before(range.upper); });
        return {block, static_cast<size_t>(it - in.begin())};
    }

    const Range* At(const Place& place) const {
        return place.block < m_blocks.size() ? &m_blocks[place.block][place.index] : nullptr;
    }

    void Next(Place& place) const {
        if (++place.index == m_blocks[place.block].size()) {
            ++place.block;
            place.index = 0;
        }
    }

    void Insert(Place place, Range range) {
        if (m_blocks.empty()) {
            m_blocks.emplace_back().push_back(range);
            m_ends.push_back(range.upper);
            m_count = 1;
            return;
        }
        if (place.block == m_blocks.size()) { // After the last one
            --place.block;
            place.index = m_blocks[place.block].size();
        }
        if (m_blocks[place.block].size() >= MaxBlock) {
            // Filled from its end: the next block starts empty. Else in halves.
            Block& full = m_blocks[place.block];
            const bool at_end =
                place.block + 1 == m_blocks.size() && place.index == full.size();
            const size_t keep = at_end ? FillBlock : full.size() / 2;
            Block rest(full.begin() + static_cast<std::ptrdiff_t>(keep), full.end());
            full.resize(keep);
            m_ends[place.block] = full.back().upper;
            const auto after = static_cast<std::ptrdiff_t>(place.block) + 1;
            m_ends.insert(m_ends.begin() + after, rest.back().upper);
            m_blocks.insert(m_blocks.begin() + after, std::move(rest));
            if (place.index > keep) {
                ++place.block;
                place.index -= keep;
            }
        }
        Block& in = m_blocks[place.block];
        in.insert(in.begin() + static_cast<std::ptrdiff_t>(place.index), range);
        m_ends[place.block] = in.back().upper;
        ++m_count;
    }

    /// Erases [from, to).
    void Erase(Place from, const Place& to) {
        if (from == to) {
            return;
        }
        const auto cut = [this](size_t block, size_t begin, size_t end) {
            Block& in = m_blocks[block];
            in.erase(in.begin() + static_cast<std::ptrdiff_t>(begin),
                     in.begin() + static_cast<std::ptrdiff_t>(end));
            m_count -= end - begin;
            if (!in.empty()) {
                m_ends[block] = in.back().upper;
            }
        };
        size_t gone_begin = from.block;
        size_t gone_end = to.block;
        if (from.block == to.block) {
            cut(from.block, from.index, to.index); // Never the whole block: `to` is in it
            return;
        }
        if (to.block < m_blocks.size() && to.index != 0) {
            cut(to.block, 0, to.index);
        }
        if (from.index != 0) {
            cut(from.block, from.index, m_blocks[from.block].size());
            ++gone_begin;
        }
        for (size_t block = gone_begin; block < gone_end; ++block) {
            m_count -= m_blocks[block].size();
        }
        m_blocks.erase(m_blocks.begin() + static_cast<std::ptrdiff_t>(gone_begin),
                       m_blocks.begin() + static_cast<std::ptrdiff_t>(gone_end));
        m_ends.erase(m_ends.begin() + static_cast<std::ptrdiff_t>(gone_begin),
                     m_ends.begin() + static_cast<std::ptrdiff_t>(gone_end));
    }

    void Add(AddressType base_address, size_t size) {
        const AddressType end_address = base_address + static_cast<AddressType>(size);
        if (end_address <= base_address) {
            return;
        }
        // Ranges that touch the new one join it: the first ending at or after its start...
        const Place first = FirstEnding<true>(base_address);
        const Range* const found = At(first);
        if (found == nullptr || found->lower > end_address) {
            Insert(first, Range{base_address, end_address});
            return;
        }
        // ...up to the first starting after its end.
        AddressType upper = end_address;
        Place last = first;
        for (const Range* range = found; range != nullptr && range->lower <= end_address;
             range = At(last)) {
            upper = (std::max)(upper, range->upper);
            Next(last);
        }
        Range& joined = m_blocks[first.block][first.index];
        joined.lower = (std::min)(joined.lower, base_address);
        joined.upper = upper;
        Place second = first;
        Next(second);
        if (first.index + 1 == m_blocks[first.block].size()) {
            m_ends[first.block] = upper;
        }
        Erase(second, last);
    }

    void Subtract(AddressType base_address, size_t size) {
        const AddressType end_address = base_address + static_cast<AddressType>(size);
        if (end_address <= base_address) {
            return;
        }
        Place first = FirstEnding<false>(base_address);
        const Range* const found = At(first);
        if (found == nullptr || found->lower >= end_address) {
            return;
        }
        if (found->lower < base_address) {
            const AddressType right_upper = found->upper;
            m_blocks[first.block][first.index].upper = base_address;
            if (first.index + 1 == m_blocks[first.block].size()) {
                m_ends[first.block] = base_address;
            }
            // Its place in its block, kept even past the end: where the next one goes.
            if (end_address < right_upper) {
                // Cut out of the middle of one range: it becomes two.
                Insert({first.block, first.index + 1}, Range{end_address, right_upper});
                return;
            }
            Next(first);
        }
        Place last = first;
        for (const Range* range = At(last); range != nullptr && range->lower < end_address;
             range = At(last)) {
            if (range->upper > end_address) {
                m_blocks[last.block][last.index].lower = end_address;
                break;
            }
            Next(last);
        }
        Erase(first, last);
    }

    void AddMany(Pairs& adds) {
        std::erase_if(adds, [](const auto& add) { return add.second <= add.first; });
        if (adds.empty()) {
            return;
        }
        if (adds.size() * 16 < m_count) { // Few, for a set of this size: one by one
            for (const auto& [lower, upper] : adds) {
                Add(lower, static_cast<size_t>(upper - lower));
            }
            return;
        }
        std::sort(adds.begin(), adds.end());
        std::vector<Range> out;
        out.reserve(m_count + adds.size());
        const auto push = [&out](AddressType lower, AddressType upper) {
            // Overlapping or touching ranges join, as in Add.
            if (!out.empty() && lower <= out.back().upper) {
                out.back().upper = (std::max)(out.back().upper, upper);
            } else {
                out.push_back(Range{lower, upper});
            }
        };
        size_t a = 0;
        ForEach([&](AddressType lower, AddressType upper) {
            for (; a < adds.size() && adds[a].first < lower; ++a) {
                push(adds[a].first, adds[a].second);
            }
            push(lower, upper);
        });
        for (; a < adds.size(); ++a) {
            push(adds[a].first, adds[a].second);
        }
        Fill(out);
    }

    void SubtractMany(Pairs& cuts) {
        // An empty cut would split a range in two that touch.
        std::erase_if(cuts, [](const auto& cut) { return cut.second <= cut.first; });
        if (cuts.empty() || m_count == 0) {
            return;
        }
        // A few cuts: in place, without rebuilding the set.
        if (cuts.size() <= 8 || cuts.size() * 16 < m_count) {
            for (const auto& [lower, upper] : cuts) {
                if (upper > lower) {
                    Subtract(lower, static_cast<size_t>(upper - lower));
                }
            }
            return;
        }
        std::sort(cuts.begin(), cuts.end());
        size_t merged = 0;
        for (size_t i = 1; i < cuts.size(); ++i) {
            if (cuts[i].first <= cuts[merged].second) {
                cuts[merged].second = (std::max)(cuts[merged].second, cuts[i].second);
            } else {
                cuts[++merged] = cuts[i];
            }
        }
        cuts.resize(merged + 1);
        std::vector<Range> out;
        out.reserve(m_count + cuts.size());
        size_t first_cut = 0;
        ForEach([&](AddressType lower, AddressType upper) {
            while (first_cut < cuts.size() && cuts[first_cut].second <= lower) {
                ++first_cut;
            }
            for (size_t k = first_cut; k < cuts.size() && cuts[k].first < upper; ++k) {
                if (cuts[k].second <= lower) {
                    continue;
                }
                if (cuts[k].first > lower) {
                    out.push_back(Range{lower, cuts[k].first});
                }
                lower = (std::max)(lower, cuts[k].second);
                if (lower >= upper) {
                    break;
                }
            }
            if (lower < upper) {
                out.push_back(Range{lower, upper});
            }
        });
        Fill(out);
    }

    /// The whole set from sorted ranges.
    void Fill(const std::vector<Range>& ranges) {
        Clear();
        for (size_t begin = 0; begin < ranges.size(); begin += FillBlock) {
            const size_t end = (std::min)(begin + FillBlock, ranges.size());
            m_blocks.emplace_back(ranges.begin() + static_cast<std::ptrdiff_t>(begin),
                                  ranges.begin() + static_cast<std::ptrdiff_t>(end));
            m_ends.push_back(m_blocks.back().back().upper);
        }
        m_count = ranges.size();
    }

    void Clear() {
        m_blocks.clear();
        m_ends.clear();
        m_count = 0;
    }

    /// `other` is left empty: a moved-from container is only "valid but unspecified", and callers
    /// hand ranges over by moving and then keep adding to the source (AccumulateFlushes).
    void Take(RangeSetImpl& other) {
        m_blocks = std::move(other.m_blocks);
        m_ends = std::move(other.m_ends);
        m_count = other.m_count;
        other.Clear();
    }

    template <typename Func>
    void ForEach(Func&& func) const {
        for (const Block& block : m_blocks) {
            for (const Range& range : block) {
                func(range.lower, range.upper);
            }
        }
    }

    template <typename Func>
    void ForEachInRange(AddressType base_addr, size_t size, Func&& func) const {
        const AddressType start_address = base_addr;
        const AddressType end_address = start_address + static_cast<AddressType>(size);
        if (end_address <= start_address) {
            return;
        }
        Place place = FirstEnding<false>(start_address);
        for (const Range* range = At(place); range != nullptr && range->lower < end_address;
             range = At(place)) {
            func((std::max)(range->lower, start_address), (std::min)(range->upper, end_address));
            Next(place);
        }
    }

    std::vector<Block> m_blocks;      ///< None is empty
    std::vector<AddressType> m_ends;  ///< Where the last range of each block ends
    size_t m_count = 0;
};

template <typename AddressType>
struct OverlapRangeSet<AddressType>::OverlapRangeSetImpl {
    using IntervalSet = boost::icl::split_interval_map<
        AddressType, s32, boost::icl::partial_enricher, std::less, boost::icl::inplace_plus,
        boost::icl::inter_section,
        ICL_INTERVAL_INSTANCE(ICL_INTERVAL_DEFAULT, AddressType, std::less), RangeSetsAllocator>;
    using IntervalType = typename IntervalSet::interval_type;

    OverlapRangeSetImpl() = default;
    ~OverlapRangeSetImpl() = default;

    void Add(AddressType base_address, size_t size) {
        AddressType end_address = base_address + static_cast<AddressType>(size);
        IntervalType interval{base_address, end_address};
        m_split_ranges_set += std::make_pair(interval, 1);
    }

    template <bool has_on_delete, typename Func>
    void Subtract(AddressType base_address, size_t size, s32 amount,
                  [[maybe_unused]] Func&& on_delete) {
        if (m_split_ranges_set.empty()) {
            return;
        }
        AddressType end_address = base_address + static_cast<AddressType>(size);
        IntervalType interval{base_address, end_address};
        m_split_ranges_set += std::make_pair(interval, -amount);
        // One pass, erasing the segments that dropped to zero or below in address order (the
        // search restarted after every erase: quadratic in the segments of the range, and the
        // GPU fencing thread does this for each downloaded buffer range while holding the buffer
        // cache's lock). Erasing a node leaves the other iterators valid.
        auto it = m_split_ranges_set.lower_bound(interval);
        const auto end_it = m_split_ranges_set.upper_bound(interval);
        while (it != end_it) {
            if (it->second > 0) {
                ++it;
                continue;
            }
            if constexpr (has_on_delete) {
                if (it->second == 0) {
                    on_delete(it->first.lower(), it->first.upper());
                }
            }
            m_split_ranges_set.erase(it++);
        }
    }

    template <typename Func>
    void ForEach(Func&& func) const {
        if (m_split_ranges_set.empty()) {
            return;
        }
        auto it = m_split_ranges_set.begin();
        auto end_it = m_split_ranges_set.end();
        for (; it != end_it; it++) {
            const AddressType inter_addr_end = it->first.upper();
            const AddressType inter_addr = it->first.lower();
            func(inter_addr, inter_addr_end, it->second);
        }
    }

    template <typename Func>
    void ForEachInRange(AddressType base_address, size_t size, Func&& func) const {
        if (m_split_ranges_set.empty()) {
            return;
        }
        const AddressType start_address = base_address;
        const AddressType end_address = start_address + size;
        const OverlapRangeSetImpl::IntervalType search_interval{start_address, end_address};
        auto it = m_split_ranges_set.lower_bound(search_interval);
        if (it == m_split_ranges_set.end()) {
            return;
        }
        auto end_it = m_split_ranges_set.upper_bound(search_interval);
        for (; it != end_it; it++) {
            auto& inter = it->first;
            AddressType inter_addr_end = inter.upper();
            AddressType inter_addr = inter.lower();
            if (inter_addr_end > end_address) {
                inter_addr_end = end_address;
            }
            if (inter_addr < start_address) {
                inter_addr = start_address;
            }
            func(inter_addr, inter_addr_end, it->second);
        }
    }

    IntervalSet m_split_ranges_set;
};

template <typename AddressType>
RangeSet<AddressType>::RangeSet() {
    m_impl = std::make_unique<RangeSet<AddressType>::RangeSetImpl>();
}

template <typename AddressType>
RangeSet<AddressType>::~RangeSet() = default;

template <typename AddressType>
RangeSet<AddressType>::RangeSet(RangeSet&& other) {
    m_impl = std::make_unique<RangeSet<AddressType>::RangeSetImpl>();
    m_impl->Take(*other.m_impl);
}

template <typename AddressType>
RangeSet<AddressType>& RangeSet<AddressType>::operator=(RangeSet&& other) {
    if (this != &other) {
        m_impl->Take(*other.m_impl);
    }
    return *this;
}

template <typename AddressType>
void RangeSet<AddressType>::Add(AddressType base_address, size_t size) {
    m_impl->Add(base_address, size);
}

template <typename AddressType>
void RangeSet<AddressType>::Subtract(AddressType base_address, size_t size) {
    m_impl->Subtract(base_address, size);
}

template <typename AddressType>
void RangeSet<AddressType>::SubtractMany(std::vector<std::pair<AddressType, AddressType>>& cuts) {
    m_impl->SubtractMany(cuts);
}

template <typename AddressType>
void RangeSet<AddressType>::AddMany(std::vector<std::pair<AddressType, AddressType>>& adds) {
    m_impl->AddMany(adds);
}

template <typename AddressType>
void RangeSet<AddressType>::Clear() {
    m_impl->Clear();
}

template <typename AddressType>
bool RangeSet<AddressType>::Empty() const {
    return m_impl->m_count == 0;
}

template <typename AddressType>
bool RangeSet<AddressType>::Intersects(AddressType base_address, size_t size) const {
    if (m_impl->m_count == 0 || size == 0) {
        return false;
    }
    const AddressType end_address = base_address + static_cast<AddressType>(size);
    const auto* const range = m_impl->At(m_impl->template FirstEnding<false>(base_address));
    return range != nullptr && range->lower < end_address;
}

template <typename AddressType>
template <typename Func>
void RangeSet<AddressType>::ForEach(Func&& func) const {
    m_impl->ForEach(std::move(func));
}

template <typename AddressType>
template <typename Func>
void RangeSet<AddressType>::ForEachInRange(AddressType base_address, size_t size,
                                           Func&& func) const {
    m_impl->ForEachInRange(base_address, size, std::move(func));
}

template <typename AddressType>
OverlapRangeSet<AddressType>::OverlapRangeSet() {
    m_impl = std::make_unique<OverlapRangeSet<AddressType>::OverlapRangeSetImpl>();
}

template <typename AddressType>
OverlapRangeSet<AddressType>::~OverlapRangeSet() = default;

template <typename AddressType>
OverlapRangeSet<AddressType>::OverlapRangeSet(OverlapRangeSet&& other) {
    m_impl = std::make_unique<OverlapRangeSet<AddressType>::OverlapRangeSetImpl>();
    m_impl->m_split_ranges_set = std::move(other.m_impl->m_split_ranges_set);
    other.m_impl->m_split_ranges_set.clear();
}

template <typename AddressType>
OverlapRangeSet<AddressType>& OverlapRangeSet<AddressType>::operator=(OverlapRangeSet&& other) {
    if (this != &other) {
        m_impl->m_split_ranges_set = std::move(other.m_impl->m_split_ranges_set);
        other.m_impl->m_split_ranges_set.clear();
    }
    return *this;
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::Add(AddressType base_address, size_t size) {
    m_impl->Add(base_address, size);
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::Subtract(AddressType base_address, size_t size) {
    m_impl->template Subtract<false>(base_address, size, 1, [](AddressType, AddressType) {});
}

template <typename AddressType>
template <typename Func>
void OverlapRangeSet<AddressType>::Subtract(AddressType base_address, size_t size,
                                            Func&& on_delete) {
    m_impl->template Subtract<true, Func>(base_address, size, 1, std::move(on_delete));
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::DeleteAll(AddressType base_address, size_t size) {
    m_impl->template Subtract<false>(base_address, size, (std::numeric_limits<s32>::max)(),
                                     [](AddressType, AddressType) {});
}

template <typename AddressType>
void OverlapRangeSet<AddressType>::Clear() {
    m_impl->m_split_ranges_set.clear();
}

template <typename AddressType>
bool OverlapRangeSet<AddressType>::Empty() const {
    return m_impl->m_split_ranges_set.empty();
}

template <typename AddressType>
template <typename Func>
void OverlapRangeSet<AddressType>::ForEach(Func&& func) const {
    m_impl->ForEach(func);
}

template <typename AddressType>
template <typename Func>
void OverlapRangeSet<AddressType>::ForEachInRange(AddressType base_address, size_t size,
                                                  Func&& func) const {
    m_impl->ForEachInRange(base_address, size, std::move(func));
}

} // namespace Common
