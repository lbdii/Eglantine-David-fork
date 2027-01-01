// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <string>
#include <utility>
#include <fmt/format.h>

#include "common/dynamic_library.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Common {

/// Tests: -1 as it goes, else 0 or 1: whether the card is asked to keep its clocks up.
inline std::atomic<int> card_boost{-1};

[[nodiscard]] inline bool OnBattery() {
#ifdef _WIN32
    SYSTEM_POWER_STATUS power{};
    return GetSystemPowerStatus(&power) != 0 && (power.BatteryFlag & 128) == 0 &&
           power.ACLineStatus == 0;
#else
    return false;
#endif
}

/// What holds the graphics card back: clock, power, temperature, and whether the computer runs on
/// its battery. NVIDIA only (NVML), besides the battery. Empty when nothing is known.
[[nodiscard]] inline std::string CardState() {
    std::string out;
#ifdef _WIN32
    SYSTEM_POWER_STATUS power{};
    if (GetSystemPowerStatus(&power) != 0 && (power.BatteryFlag & 128) == 0) {
        out = fmt::format("{}, battery {} %", power.ACLineStatus == 1 ? "plugged in" : "ON BATTERY",
                          static_cast<unsigned>(power.BatteryLifePercent));
    }
    struct Nvml {
        DynamicLibrary library;
        void* device{};
        int (*clock)(void*, unsigned, unsigned*){};
        int (*most_clock)(void*, unsigned, unsigned*){};
        int (*usage)(void*, unsigned*){};
        int (*limit)(void*, unsigned*){};
        int (*heat)(void*, unsigned, unsigned*){};
        int (*busy)(void*, unsigned*){};
        int (*reasons)(void*, unsigned long long*){};
        Nvml() {
            int (*init)(){};
            int (*get)(unsigned, void**){};
            if (!library.Open("nvml.dll") || !library.GetSymbol("nvmlInit_v2", &init) ||
                !library.GetSymbol("nvmlDeviceGetHandleByIndex_v2", &get) || init() != 0 ||
                get(0, &device) != 0) {
                device = nullptr;
                return;
            }
            (void)library.GetSymbol("nvmlDeviceGetClockInfo", &clock);
            (void)library.GetSymbol("nvmlDeviceGetMaxClockInfo", &most_clock);
            (void)library.GetSymbol("nvmlDeviceGetPowerUsage", &usage);
            (void)library.GetSymbol("nvmlDeviceGetEnforcedPowerLimit", &limit);
            (void)library.GetSymbol("nvmlDeviceGetTemperature", &heat);
            (void)library.GetSymbol("nvmlDeviceGetUtilizationRates", &busy);
            (void)library.GetSymbol("nvmlDeviceGetCurrentClocksThrottleReasons", &reasons);
        }
    };
    static Nvml nvml;
    if (nvml.device == nullptr) {
        return out;
    }
    const auto add = [&out](const std::string& text) { out += (out.empty() ? "" : ", ") + text; };
    unsigned value = 0, most = 0;
    for (const auto& [kind, name] : {std::pair{0U, "core"}, std::pair{2U, "memory"}}) {
        if (nvml.clock != nullptr && nvml.clock(nvml.device, kind, &value) == 0) {
            most = 0;
            if (nvml.most_clock != nullptr) {
                (void)nvml.most_clock(nvml.device, kind, &most);
            }
            add(fmt::format("{} {} of {} MHz", name, value, most));
        }
    }
    if (nvml.usage != nullptr && nvml.usage(nvml.device, &value) == 0) {
        most = 0;
        if (nvml.limit != nullptr) {
            (void)nvml.limit(nvml.device, &most);
        }
        add(fmt::format("{:.0f} W (limit {:.0f})", value / 1000.0, most / 1000.0));
    }
    if (nvml.heat != nullptr && nvml.heat(nvml.device, 0, &value) == 0) {
        add(fmt::format("{} C", value));
    }
    unsigned rates[2]{};
    if (nvml.busy != nullptr && nvml.busy(nvml.device, rates) == 0) {
        add(fmt::format("busy {} %", rates[0]));
    }
    unsigned long long why = 0;
    if (nvml.reasons != nullptr && nvml.reasons(nvml.device, &why) == 0) {
        std::string list;
        for (const auto& [bit, name] :
             {std::pair{0x1ULL, "idle"}, {0x2ULL, "set clock"}, {0x4ULL, "power limit"},
              {0x8ULL, "hardware slowdown"}, {0x20ULL, "heat"}, {0x40ULL, "hardware heat"},
              {0x80ULL, "power brake"}}) {
            if ((why & bit) != 0) {
                list += (list.empty() ? "" : "+") + std::string{name};
            }
        }
        add("held by " + (list.empty() ? std::string{"nothing"} : list));
    }
#endif
    return out;
}

} // namespace Common
