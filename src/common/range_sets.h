// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Common {

template <typename AddressType>
class RangeSet {
public:
    RangeSet();
    ~RangeSet();

    RangeSet(RangeSet const&) = delete;
    RangeSet& operator=(RangeSet const&) = delete;

    RangeSet(RangeSet&& other);
    RangeSet& operator=(RangeSet&& other);

    void Add(AddressType base_address, size_t size);
    void Subtract(AddressType base_address, size_t size);
    /// Subtracts every [first, second) of `cuts` (any order, may overlap) in one pass: a
    /// Subtract per range moves the rest of the array each time (quadratic for thousands).
    void SubtractMany(std::vector<std::pair<AddressType, AddressType>>& cuts);
    /// Adds every [first, second) of `adds` (any order, may overlap) in one pass.
    void AddMany(std::vector<std::pair<AddressType, AddressType>>& adds);
    void Clear();
    bool Empty() const;

    /// Whether any range overlaps [base_address, base_address + size): one lookup.
    bool Intersects(AddressType base_address, size_t size) const;

    template <typename Func>
    void ForEach(Func&& func) const;

    template <typename Func>
    void ForEachInRange(AddressType device_addr, size_t size, Func&& func) const;

private:
    struct RangeSetImpl;
    std::unique_ptr<RangeSetImpl> m_impl;
};

template <typename AddressType>
class OverlapRangeSet {
public:
    OverlapRangeSet();
    ~OverlapRangeSet();

    OverlapRangeSet(OverlapRangeSet const&) = delete;
    OverlapRangeSet& operator=(OverlapRangeSet const&) = delete;

    OverlapRangeSet(OverlapRangeSet&& other);
    OverlapRangeSet& operator=(OverlapRangeSet&& other);

    void Add(AddressType base_address, size_t size);
    void Subtract(AddressType base_address, size_t size);

    template <typename Func>
    void Subtract(AddressType base_address, size_t size, Func&& on_delete);

    void DeleteAll(AddressType base_address, size_t size);
    void Clear();
    bool Empty() const;

    template <typename Func>
    void ForEach(Func&& func) const;

    template <typename Func>
    void ForEachInRange(AddressType device_addr, size_t size, Func&& func) const;

private:
    struct OverlapRangeSetImpl;
    std::unique_ptr<OverlapRangeSetImpl> m_impl;
};

} // namespace Common
