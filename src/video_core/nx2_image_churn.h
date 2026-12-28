// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"

namespace VideoCommon {
/// v259 diagnostics, EDEN_NX2_TC_CHURN=1: which images the texture cache creates again and again.
class Nx2ImageChurn {
public:
    static bool Enabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_TC_CHURN");
            return value != nullptr && value[0] == '1';
        }();
        return enabled;
    }
    static u64 Shape(u32 format, u32 type, u32 levels, u32 layers, u32 width, u32 height) {
        return (u64{format} << 56) | (u64{type & 0xF} << 52) | (u64{levels & 0xF} << 48) |
               (u64{layers & 0xFFF} << 36) | (u64{width & 0x3FFFF} << 18) | (height & 0x3FFFF);
    }
    void Create(u64 address, u64 shape, bool render_target, u64 bytes, u64 frame) {
        ++created;
        render_targets += render_target;
        total_bytes += bytes;
        auto& entry = seen[address];
        if (entry.shapes.empty()) {
            ++fresh;
        } else if (const auto it = std::ranges::find(entry.shapes, shape, &Seen::shape);
                   it != entry.shapes.end()) {
            ++again;
            const u64 age = frame - it->deleted;
            ++ages[age < 60 ? 0 : age < 300 ? 1 : age < 1200 ? 2 : 3];
        } else {
            ++resized;
        }
        if (std::ranges::find(entry.shapes, shape, &Seen::shape) == entry.shapes.end()) {
            entry.shapes.push_back({shape, frame});
        }
        auto& stat = shapes[shape];
        ++stat.count;
        stat.bytes += bytes;
        stat.render_target += render_target;
        stat.address = address;
        ++addresses[address];
        if (frame - reported >= 600) {
            Report();
            reported = frame;
        }
    }
    void Delete(u64 address, u64 shape, u64 idle, bool bad_overlap, u64 frame) {
        ++deleted;
        deleted_bad_overlap += bad_overlap;
        idle_sum += idle;
        const auto it = seen.find(address);
        if (it != seen.end()) {
            for (Seen& item : it->second.shapes) {
                if (item.shape == shape) {
                    item.deleted = frame;
                }
            }
        }
    }

private:
    struct Seen {
        u64 shape;
        u64 deleted;
    };
    struct Address {
        std::vector<Seen> shapes;
    };
    struct Stat {
        u64 count{}, bytes{}, render_target{}, address{};
    };
    void Report() {
        std::vector<std::pair<u64, Stat>> top(shapes.begin(), shapes.end());
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
        std::string text;
        for (size_t i = 0; i < std::min<size_t>(top.size(), 14); ++i) {
            const u64 k = top[i].first;
            const Stat& s = top[i].second;
            text += fmt::format(" | {}x f{} t{} {}x{} lv{} la{} rt{} {}K {:#x}", s.count, k >> 56,
                                (k >> 52) & 0xF, (k >> 18) & 0x3FFFF, k & 0x3FFFF, (k >> 48) & 0xF,
                                (k >> 36) & 0xFFF, s.render_target, s.bytes / s.count / 1024,
                                s.address);
        }
        LOG_INFO(HW_GPU,
                 "Image churn (600 frames): {} created ({} render targets, {} MiB): {} new "
                 "addresses, {} new shape at a known address, {} same image again (away <60: {}, "
                 "<300: {}, <1200: {}, more: {}); {} addresses, {} shapes; {} deleted, {} bad "
                 "overlap, mean life {}{}",
                 created, render_targets, total_bytes >> 20, fresh, resized, again, ages[0], ages[1],
                 ages[2], ages[3], addresses.size(), shapes.size(), deleted, deleted_bad_overlap,
                 deleted != 0 ? idle_sum / deleted : 0, text);
        created = render_targets = total_bytes = fresh = resized = again = 0;
        deleted = deleted_bad_overlap = idle_sum = 0;
        ages = {};
        shapes.clear();
        addresses.clear();
        if (seen.size() > 200000) {
            seen.clear();
        }
    }
    std::unordered_map<u64, Address> seen;
    std::unordered_map<u64, Stat> shapes;
    std::unordered_map<u64, u64> addresses;
    std::array<u64, 4> ages{};
    u64 created{}, render_targets{}, total_bytes{}, fresh{}, resized{}, again{};
    u64 deleted{}, deleted_bad_overlap{}, idle_sum{}, reported{};
};
inline Nx2ImageChurn g_nx2_image_churn; // GPU back thread, under the texture cache lock
} // namespace VideoCommon
