// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include "common/jit_guest_map.h"
#include "common/nx2_large_pages.h"
#include "common/nx2_live.h"
#include "common/nx2_regions.h"
#include <fstream>
#include <map>
#include <set>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>
#include <functional>
#include <tuple>

#include <windows.h>

#include <psapi.h>
#include <tlhelp32.h>

#include "common/cpu_layout.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/string_util.h"
#include "common/settings.h"
#include "common/game_ids.h"
#include "common/windows/cpu_layout.h"
#include "common/nx2_front_wait.h"
#include "common/nx2_core_idle.h"

namespace Common::Windows {
namespace {

std::optional<CpuThreadLayout> ReadLayout() {
    if (GetActiveProcessorGroupCount() != 1) {
        return std::nullopt;
    }
    DWORD_PTR allowed{}, system{};
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system)) {
        return std::nullopt;
    }
    DWORD size{};
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &size);
    if (size == 0) {
        return std::nullopt;
    }
    std::vector<u8> buffer(size);
    if (!GetLogicalProcessorInformationEx(
            RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()),
            &size)) {
        return std::nullopt;
    }
    std::vector<CpuCacheDomain> caches;
    std::vector<u64> cores;
    for (size_t offset = 0; offset < size;) {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
            buffer.data() + offset);
        if (size - offset < 8 || info->Size < 8 || info->Size > size - offset) {
            return std::nullopt;
        }
        if (info->Relationship == RelationCache && info->Cache.Level == 3) {
            if (info->Cache.GroupMask.Group != 0) {
                return std::nullopt;
            }
            caches.push_back({static_cast<u64>(info->Cache.GroupMask.Mask), info->Cache.CacheSize});
        } else if (info->Relationship == RelationProcessorCore) {
            if (info->Processor.GroupCount != 1 || info->Processor.GroupMask[0].Group != 0) {
                return std::nullopt;
            }
            cores.push_back(static_cast<u64>(info->Processor.GroupMask[0].Mask));
        }
        offset += info->Size;
    }
    return MakeCpuThreadLayout(static_cast<u64>(allowed), caches, cores);
}

u64 ThreadMask(std::wstring_view name, const CpuThreadLayout& layout) {
    if (name == L"GPUBack") {
        return layout.backend;
    }
    if (name == L"GPU" && layout.front != 0) {
        return layout.front;
    }
    if (name == L"HostTiming" || name == L"DSP_AudioRenderer_Main" || name == L"audio" ||
        name == L"AudioRenderSystemManager" || name == L"CPUPlacement") {
        return layout.support;
    }
    return layout.foreground;
}

void ApplyLayout(const CpuThreadLayout& layout) {
    DWORD_PTR allowed{}, system{};
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) ||
        static_cast<u64>(allowed) !=
            (layout.foreground | layout.backend | layout.support | layout.front)) {
        return;
    }
    const DWORD owner = GetCurrentProcessId();
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL found = Thread32First(snapshot, &entry); found;
         found = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != owner) {
            continue;
        }
        const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_INFORMATION,
                                         FALSE, entry.th32ThreadID);
        if (thread == nullptr) {
            continue;
        }
        if (GetProcessIdOfThread(thread) == owner) {
            PWSTR text{};
            GetThreadDescription(thread, &text);
            const u64 mask =
                ThreadMask(text != nullptr ? std::wstring_view{text} : std::wstring_view{}, layout);
            GROUP_AFFINITY current{};
            if (GetThreadGroupAffinity(thread, &current) && current.Group == 0 &&
                static_cast<u64>(current.Mask) != mask) {
                SetThreadAffinityMask(thread, static_cast<DWORD_PTR>(mask));
            }
            if (text != nullptr) {
                LocalFree(text);
            }
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
}

class CpuLayoutPolicy {
public:
    CpuLayoutPolicy() {
        // Only CPUs with two cache domains of different sizes (X3D) get a layout: OoT Kakariko
        // on a 9950X3D, 3 runs each: 45.2 FPS left to Windows, 48.1 with the front sharing the
        // foreground cores, 51.0 with a core of its own.
        auto selected = ReadLayout();
        if (selected) {
            // The front parses every command list and feeds the back: on a core of its own it no
            // longer shares one with busy guest cores (Ocarina's audio threads).
            selected->foreground &= ~selected->front;
        }
        if (!selected) {
            LOG_INFO(Common, "NX2 CPU layout: unsupported topology or restricted process affinity");
            return;
        }
        LOG_INFO(Common,
                 "NX2 CPU layout: foreground {:#x}, backend {:#x}, front {:#x}, support {:#x}",
                 selected->foreground, selected->backend, selected->front, selected->support);
        worker = std::jthread([this, layout = *selected](std::stop_token stop) {
            SetThreadDescription(GetCurrentThread(), L"CPUPlacement");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            while (!stop.stop_requested()) {
                ApplyLayout(layout);
                std::unique_lock lock{mutex};
                condition.wait_for(lock, stop, std::chrono::seconds{1}, [] { return false; });
            }
        });
    }

private:
    std::mutex mutex;
    std::condition_variable_any condition;
    std::jthread worker;
};

} // namespace

// EDEN_NX2_CPU_LAYOUT (Intel hybrid CPUs, Mario Kart World): each emulated core (CPUCore_N) gets
// performance core N, both of its hardware threads, to itself; everything else runs elsewhere:
//   "pe": every other thread on the efficiency cores;
//   "ps": the GPU threads on the efficiency cores, the remaining ones there too.
// Two busy threads on the two hardware threads of one core each ran at ~60% speed.
class HybridLayoutPolicy {
public:
    explicit HybridLayoutPolicy(std::string_view mode) {
        DWORD size{};
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &size);
        std::vector<u8> buffer(size);
        if (size == 0 || !GetLogicalProcessorInformationEx(
                             RelationProcessorCore,
                             reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()),
                             &size)) {
            return;
        }
        for (size_t offset = 0; offset < size;) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                buffer.data() + offset);
            if (info->Processor.GroupMask[0].Group == 0) {
                const u64 mask = static_cast<u64>(info->Processor.GroupMask[0].Mask);
                // EfficiencyClass: higher is faster (P-cores 1, E-cores 0 on Alder Lake).
                (info->Processor.EfficiencyClass > 0 ? performance : efficiency).push_back(mask);
            }
            offset += info->Size;
        }
        if (performance.size() < 6 || efficiency.empty()) {
            uniform = UniformCores();
        }
        if (uniform.empty() && (performance.size() < 6 || efficiency.empty())) {
            LOG_INFO(Common, "NX2 hybrid CPU layout: needs 6 performance cores and efficiency "
                             "cores ({} and {} found)",
                     performance.size(), efficiency.size());
            return;
        }
        for (const u64 mask : efficiency) {
            others |= mask;
        }
        LogMemory();
        ExceptionRing();
        gpu_mode = mode == "pg" || mode == "pf" || mode == "pq";
        front_shares_back = mode == "pf";
        front_own_core = mode == "pq";
        cores_first = mode == "pc";
        if (!uniform.empty()) {
            SortByRank();
        } else {
            LOG_INFO(Common, "NX2 hybrid CPU layout: emulated cores on {} performance cores, other "
                             "threads on {:#x}",
                     performance.size(), others);
        }
        worker = std::jthread([this](std::stop_token stop) {
            SetThreadDescription(GetCurrentThread(), L"CPUPlacement");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            while (!stop.stop_requested()) {
                ReadPin();
                Apply();
                static u32 seconds = 0;
                if (seconds < 5) {
                    AllocTrace::Install();
                }
                if (++seconds % 5 == 0) {
                    LogClocks();
                }
                if (seconds % 10 == 8) {
                    TrimIdleBlocks();
                }
                std::unique_lock lock{mutex};
                condition.wait_for(lock, stop, std::chrono::seconds{1}, [] { return false; });
            }
        });
    }

private:
    /// The cores of a CPU without efficiency cores (Ryzen, older Intel): six or more, all with two
    /// hardware threads and one last level cache. Empty otherwise: Windows places the threads.
    /// EDEN_NX2_UNIFORM_LAYOUT=0: always empty.
    std::vector<u64> UniformCores() const {
        if (const char* v = std::getenv("EDEN_NX2_UNIFORM_LAYOUT"); v != nullptr && v[0] == '0') {
            return {};
        }
        const std::vector<u64>& cores = performance.empty() ? efficiency : performance;
        if ((!performance.empty() && !efficiency.empty()) || cores.size() < 6) {
            return {};
        }
        u64 all = 0;
        for (const u64 mask : cores) {
            if (std::popcount(mask) != 2) {
                return {};
            }
            all |= mask;
        }
        DWORD size{};
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &size);
        std::vector<u8> buffer(size);
        if (size == 0 || !GetLogicalProcessorInformationEx(
                             RelationCache,
                             reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()),
                             &size)) {
            return {};
        }
        for (size_t offset = 0; offset < size;) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                buffer.data() + offset);
            if (info->Cache.Level == 3 && info->Cache.GroupMask.Group == 0 &&
                static_cast<u64>(info->Cache.GroupMask.Mask) == all) {
                return cores;
            }
            offset += info->Size;
        }
        return {};
    }
    /// The cores the firmware ranks highest (they clock higher) last, for the GPU back.
    void SortByRank() {
        std::array<u32, 64> rank{};
        ULONG size = 0;
        GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
        std::vector<u8> buffer(size);
        if (size != 0 && GetSystemCpuSetInformation(
                             reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), size, &size,
                             GetCurrentProcess(), 0)) {
            for (size_t offset = 0; offset + 8 <= size;) {
                const auto* info =
                    reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
                if (info->Size == 0) {
                    break;
                }
                if (info->Type == CpuSetInformation && info->CpuSet.Group == 0 &&
                    info->CpuSet.LogicalProcessorIndex < 64) {
                    rank[info->CpuSet.LogicalProcessorIndex] = info->CpuSet.SchedulingClass;
                }
                offset += info->Size;
            }
        }
        const auto rank_of = [&](u64 mask) {
            return rank[static_cast<size_t>(std::countr_zero(mask))];
        };
        std::ranges::stable_sort(uniform, {}, rank_of);
        std::string text;
        for (const u64 mask : uniform) {
            text += fmt::format(" {:#x} ({})", mask, rank_of(mask));
        }
        LOG_INFO(Common, "NX2 CPU layout: {} equal cores of two threads, by rank:{}", uniform.size(),
                 text);
    }
    /// v409, equal cores: the GPU back and the GPU front each have a core to themselves (the last
    /// two), which they fill most of the time; emulated core N the first hardware thread of core N;
    /// everything else the second ones. With six cores, emulated cores 4-5 have the second threads
    /// of cores 2-3. EDEN_NX2_LAYOUT_LIVE=1: 0 in nx2_layout.txt gives every thread every core.
    u64 UniformMask(std::wstring_view name, bool emulated, size_t core) const {
        const size_t count = uniform.size();
        const auto second = [&](size_t i) { return uniform[i] & ~Low(uniform[i]); };
        if (pin == 0) {
            u64 all = 0;
            for (const u64 mask : uniform) {
                all |= mask;
            }
            return all;
        }
        if (name == L"GPUBack" || name == L"GPURender") {
            return uniform[count - 1];
        }
        if (name == L"GPU") {
            return uniform[count - 2];
        }
        const size_t shared = count - 2;
        if (emulated && core < 8) {
            return core < shared ? Low(uniform[core]) : second(2 + (core - shared) % (shared - 2));
        }
        u64 rest = 0;
        for (size_t i = 0; i < shared; ++i) {
            // With six cores two of the second threads run emulated cores already.
            if (count >= 8 || i < 2) {
                rest |= second(i);
            }
        }
        for (size_t i = 6; i < shared; ++i) { // Cores nothing else has.
            rest |= uniform[i];
        }
        const u64 front = second(count - 2);
        const u64 back = second(count - 1);
        const bool vulkan = name == L"VulkanWorker";
        switch (Common::Nx2Live::Get(Common::Nx2Live::WorkerPlace, 0)) {
        case 1:
            return vulkan ? front : rest;
        case 2:
            return vulkan ? back : rest;
        case 3:
            return vulkan ? front : back;
        case 4:
            return front | back;
        case 5:
            return rest | front | back;
        case 6:
            return vulkan ? rest : front | back;
        case 7:
            return vulkan ? second(4) : rest;
        case 8:
            return vulkan ? second(4) : rest & ~second(4);
        case 9:
            return vulkan ? second(4) : second(5);
        case 10:
            return vulkan ? second(4) : name == L"HostTiming" ? second(5) : rest & ~second(4);
        default:
            break;
        }
        return rest;
    }
    /// What the emulator's speed depends on outside of it: the memory's speed (rated and as set in
    /// the firmware) and whether Windows lets this user have large pages.
    /// EDEN_NX2_LAYOUT_LIVE=1, every 5 s: what the NVIDIA card draws and runs at (a laptop's
    /// processor and card share a power budget and a heat sink), and the processor's limit.
    static void LogClocks() {
        static const bool wanted = [] {
            const char* value = std::getenv("EDEN_NX2_LAYOUT_LIVE");
            return value != nullptr && value[0] == '1';
        }();
        if (!wanted) {
            return;
        }
        struct Rates {
            unsigned gpu, memory;
        };
        struct Api {
            void* device{};
            int (*power)(void*, unsigned*){};
            int (*limit)(void*, unsigned*){};
            int (*clock)(void*, int, unsigned*){};
            int (*rates)(void*, Rates*){};
            int (*temperature)(void*, int, unsigned*){};
            int (*reasons)(void*, unsigned long long*){};
        };
        static const Api api = [] {
            Api a;
            const HMODULE module = LoadLibraryW(L"nvml.dll");
            if (module == nullptr) {
                return a;
            }
            const auto get = [module]<typename T>(T& target, const char* name) {
                target = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(module, name)));
                return target != nullptr;
            };
            int (*init)(){};
            int (*handle)(unsigned, void**){};
            if (get(init, "nvmlInit_v2") && get(handle, "nvmlDeviceGetHandleByIndex_v2") &&
                init() == 0 && handle(0, &a.device) == 0) {
                get(a.power, "nvmlDeviceGetPowerUsage");
                get(a.limit, "nvmlDeviceGetEnforcedPowerLimit");
                get(a.clock, "nvmlDeviceGetClockInfo");
                get(a.rates, "nvmlDeviceGetUtilizationRates");
                get(a.temperature, "nvmlDeviceGetTemperature");
                get(a.reasons, "nvmlDeviceGetCurrentClocksThrottleReasons");
            }
            return a;
        }();
        unsigned power = 0, limit = 0, clock = 0, memory = 0, temperature = 0;
        unsigned long long reasons = 0;
        Rates rates{};
        if (api.device != nullptr) {
            if (api.power) api.power(api.device, &power);
            if (api.limit) api.limit(api.device, &limit);
            if (api.clock) api.clock(api.device, 0, &clock), api.clock(api.device, 2, &memory);
            if (api.rates) api.rates(api.device, &rates);
            if (api.temperature) api.temperature(api.device, 0, &temperature);
            if (api.reasons) api.reasons(api.device, &reasons);
        }
        struct Processor {
            ULONG number, max_mhz, current_mhz, limit_mhz, max_idle, current_idle;
        };
        std::array<Processor, 64> processors{};
        using Information = LONG(WINAPI*)(int, void*, ULONG, void*, ULONG);
        static const auto information = reinterpret_cast<Information>(reinterpret_cast<void*>(
            GetProcAddress(LoadLibraryW(L"powrprof.dll"), "CallNtPowerInformation")));
        if (information != nullptr) {
            information(11, nullptr, 0, processors.data(), sizeof(processors));
        }
        LOG_INFO(Common,
                 "Clocks: card {:.1f} W of {:.0f}, {} MHz, memory {} MHz, busy {} %, {} C, held back "
                 "by {:#x}; processor {} MHz of {}, limit {}; large pages {} MiB, {} refused",
                 power / 1000.0, limit / 1000.0, clock, memory, rates.gpu, temperature, reasons,
                 processors[0].current_mhz, processors[0].max_mhz, processors[0].limit_mhz,
                 Common::LargePages::g_bytes.load() >> 20, Common::LargePages::g_refused.load() >> 20);
        MEMORYSTATUSEX host{};
        host.dwLength = sizeof(host);
        GlobalMemoryStatusEx(&host);
        PROCESS_MEMORY_COUNTERS_EX own{};
        K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&own),
                                sizeof(own));
        static u64 faults = 0;
        LOG_INFO(Common,
                 "Memory: {} MiB free of {}, {} MiB more can be promised; this program: {} MiB held, "
                 "{} MiB its own; {} page faults since the last line",
                 host.ullAvailPhys >> 20, host.ullTotalPhys >> 20, host.ullAvailPageFile >> 20,
                 own.WorkingSetSize >> 20, own.PrivateUsage >> 20, own.PageFaultCount - faults);
        faults = own.PageFaultCount;
        // What fills the memory as a zone loads (stalls of 2.5 s with 16 GB): each step once.
        static size_t step = 0;
        constexpr std::array<u64, 4> Steps{8500, 10000, 11500, 13000};
        if (step < Steps.size() && (own.PrivateUsage >> 20) > Steps[step]) {
            ++step;
            MemoryMap();
        }
    }
    /// What bounds the processor's clock on a laptop: mains or battery, and the power plan's limits.
    static void LogPower() {
        SYSTEM_POWER_STATUS status{};
        GetSystemPowerStatus(&status);
        const HMODULE module = LoadLibraryW(L"powrprof.dll");
        if (module == nullptr) {
            return;
        }
        using GetScheme = DWORD(WINAPI*)(HKEY, GUID**);
        using ReadIndex = DWORD(WINAPI*)(HKEY, const GUID*, const GUID*, const GUID*, LPDWORD);
        using GetOverlay = DWORD(WINAPI*)(GUID*);
        const auto get = [&]<typename T>(const char* name) {
            return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(module, name)));
        };
        const auto scheme_of = get.operator()<GetScheme>("PowerGetActiveScheme");
        const auto read = get.operator()<ReadIndex>(
            status.ACLineStatus == 0 ? "PowerReadDCValueIndex" : "PowerReadACValueIndex");
        const auto overlay_of = get.operator()<GetOverlay>("PowerGetEffectiveOverlayScheme");
        GUID* scheme = nullptr;
        if (scheme_of == nullptr || read == nullptr || scheme_of(nullptr, &scheme) != 0) {
            return;
        }
        constexpr GUID Processor{0x54533251, 0x82be, 0x4824,
                                 {0x96, 0xc1, 0x47, 0xb6, 0x0b, 0x74, 0x0d, 0x00}};
        const auto value = [&](const GUID& setting) -> s64 {
            DWORD index = 0;
            return read(nullptr, scheme, &Processor, &setting, &index) == 0 ? s64{index} : -1;
        };
        GUID overlay{};
        if (overlay_of != nullptr) {
            overlay_of(&overlay);
        }
        LOG_INFO(Common,
                 "Power: {}, plan {:08x}, mode {:08x}, processor {} to {} %, boost {}, preference {} "
                 "(0 = speed)",
                 status.ACLineStatus == 1 ? "mains" : status.ACLineStatus == 0 ? "battery" : "?",
                 scheme->Data1, overlay.Data1,
                 value({0x893dee8e, 0x2bef, 0x41e0, {0x89, 0xc6, 0xb5, 0x5d, 0x09, 0x29, 0x96, 0x4c}}),
                 value({0xbc5038f7, 0x23e0, 0x4960, {0x96, 0xda, 0x33, 0xab, 0xaf, 0x59, 0x35, 0xec}}),
                 value({0xbe337238, 0x0d82, 0x4146, {0xa9, 0x60, 0x4f, 0x37, 0x49, 0xd4, 0x70, 0xc7}}),
                 value({0x36687f9e, 0xe3a5, 0x4dbf, {0xb1, 0xdc, 0x15, 0xeb, 0x38, 0x1c, 0x68, 0x63}}));
        LocalFree(scheme);
    }
    static void LogMemory() {
        const DWORD size = GetSystemFirmwareTable('RSMB', 0, nullptr, 0);
        std::vector<u8> table(size);
        std::string modules;
        if (size > 8 && GetSystemFirmwareTable('RSMB', 0, table.data(), size) == size) {
            for (size_t at = 8; at + 4 <= table.size();) {
                const u8 type = table[at], length = table[at + 1];
                if (length < 4 || at + length > table.size()) {
                    break;
                }
                const auto word = [&](size_t offset) -> u32 {
                    return offset + 2 <= length
                               ? static_cast<u32>(table[at + offset] | table[at + offset + 1] << 8)
                               : 0u;
                };
                if (type == 17 && word(0x0C) != 0) {
                    u32 mib = word(0x0C);
                    if (mib == 0x7FFF && length >= 0x20) {
                        mib = word(0x1C) | word(0x1E) << 16;
                    }
                    modules += fmt::format(" {} MiB rated {} MT/s runs at {} MT/s;", mib,
                                           word(0x15), word(0x20));
                }
                at += length;
                while (at + 1 < table.size() && (table[at] != 0 || table[at + 1] != 0)) {
                    ++at;
                }
                at += 2;
                if (type == 127) {
                    break;
                }
            }
        }
        bool large_pages = false;
        HANDLE token{};
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            LUID wanted{};
            DWORD bytes{};
            GetTokenInformation(token, TokenPrivileges, nullptr, 0, &bytes);
            std::vector<u8> data(bytes);
            if (LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &wanted) && bytes != 0 &&
                GetTokenInformation(token, TokenPrivileges, data.data(), bytes, &bytes)) {
                const auto* list = reinterpret_cast<const TOKEN_PRIVILEGES*>(data.data());
                for (DWORD i = 0; i < list->PrivilegeCount; ++i) {
                    large_pages |= list->Privileges[i].Luid.LowPart == wanted.LowPart &&
                                   list->Privileges[i].Luid.HighPart == wanted.HighPart;
                }
            }
            CloseHandle(token);
        }
        LOG_INFO(Common, "Memory:{} large pages allowed for this user: {}", modules, large_pages);
        LogPower();
    }
    static u64 Low(u64 mask) {
        return mask & (~mask + 1);
    }
    /// The efficiency cores left to everything else.
    u64 Others() const {
        return pin == 5 || pin == 7 ? others & ~efficiency[0]
               : pin == 3 || pin == 4 ? others & ~(efficiency[0] | efficiency[1])
                                      : others;
    }
    u64 Second(size_t i) const {
        return performance[i] & ~Low(performance[i]);
    }
    /// v286: every emulated core has a hardware thread no other time-critical thread may use.
    /// Emulated cores 4-5 shared two of them with each other and the Vulkan worker: Windows queues
    /// a thread with a narrow affinity on one processor, so either waited 20-180 ms behind the
    /// other one's idle spin (109 stalls in 4 logs, 97 of them on cores 4-5).
    /// 1: cores 0-1 on both hardware threads of their own core (somewhere to go when a system
    /// thread takes one); 2: on the first one only.
    /// 3: emulated cores 4-5 on two efficiency cores of their own, so that cores 2-3 keep their
    /// whole physical core (both hardware threads); 4: the same, cores 0-3 on one thread each.
    /// 5: the front on an efficiency core of its own, emulated cores 4-5 on the two hardware
    /// threads of its performance core (cores 0-3 share with nobody but the Vulkan worker);
    /// 6: the front beside the back instead; 7: 5 with core 5 beside emulated core 3.
    u64 PinnedMask(size_t core) const {
        if (pin >= 5) {
            return core < 4    ? Low(performance[core])
                   : core == 4 ? Low(performance[4])
                   : pin == 7  ? Second(3)
                               : Second(4);
        }
        if (pin >= 3) {
            if (core >= 4) {
                return efficiency[core - 4];
            }
            return pin == 3 ? performance[core] : Low(performance[core]);
        }
        if (core < 2) {
            return pin == 1 ? performance[core] : Low(performance[core]);
        }
        return core < 4 ? Low(performance[core]) : Second(core - 2);
    }
    /// EDEN_NX2_PQ_PIN=<0|1|2>[worker: m = second threads of cores 0-1, e = efficiency cores,
    /// f = beside the front, b = m and e]. With EDEN_NX2_LAYOUT_LIVE=1 the file nx2_layout.txt
    /// holds the same value and is read again every second (comparisons in one session).
    static void ReadLive() {
        static const bool on = [] {
            const char* live = std::getenv("EDEN_NX2_LAYOUT_LIVE");
            return live != nullptr && live[0] == '1';
        }();
        if (!on) {
            return;
        }
        std::ifstream file{Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "nx2_live.txt"};
        if (!file) {
            return;
        }
        std::array<s64, Common::Nx2Live::Count> read;
        read.fill(-1);
        std::string line;
        while (std::getline(file, line)) {
            const size_t equal = line.find('=');
            if (equal == std::string::npos) {
                continue;
            }
            for (size_t i = 0; i < read.size(); ++i) {
                if (std::string_view{line}.substr(0, equal) == Common::Nx2Live::g_values[i].name) {
                    read[i] = std::strtoll(line.c_str() + equal + 1, nullptr, 10);
                }
            }
        }
        for (size_t i = 0; i < read.size(); ++i) {
            if (Common::Nx2Live::g_values[i].value.exchange(read[i]) != read[i]) {
                LOG_INFO(Common, "Live: {} = {}", Common::Nx2Live::g_values[i].name, read[i]);
            }
        }
    }
    /// EDEN_NX2_EXCEPTION_RING=1: the process's last 256 exceptions (most are guest accesses to
    /// protected pages) in log\exceptions.bin, a mapped file that outlives a process that dies
    /// without a word (an exception in compiled code nobody can unwind calls no crash filter).
    static void ExceptionRing() {
        const char* value = std::getenv("EDEN_NX2_EXCEPTION_RING");
        if (value == nullptr || value[0] != '1') {
            return;
        }
        struct Entry {
            u64 tsc, code, rip, address, rsp, thread, r15, first_stack;
            std::array<u64, 16> callers; ///< for errors in the emulator's own code
        };
        struct Ring {
            u64 module_base;
            std::atomic<u64> count;
            u64 unused[6];
            std::array<Entry, 256> entries;
        };
        static Ring* ring = nullptr;
        const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "exceptions.bin";
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
        const HANDLE mapping =
            CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(Ring), nullptr);
        if (mapping == nullptr) {
            return;
        }
        ring = static_cast<Ring*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Ring)));
        if (ring == nullptr) {
            return;
        }
        ring->module_base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
        AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* info) -> LONG {
            const auto& record = *info->ExceptionRecord;
            const auto& context = *info->ContextRecord;
            Entry& entry = ring->entries[ring->count.fetch_add(1) % 256];
            entry = {.tsc = __rdtsc(),
                     .code = record.ExceptionCode,
                     .rip = context.Rip,
                     .address = record.NumberParameters > 1 ? record.ExceptionInformation[1] : 0,
                     .rsp = context.Rsp,
                     .thread = GetCurrentThreadId(),
                     .r15 = context.R15,
                     .first_stack = 0,
                     .callers = {}};
            if (record.ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
                SIZE_T read{};
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(context.Rsp),
                                  &entry.first_stack, sizeof(u64), &read);
            }
            // (0x20474343: a C++ exception.)
            if ((record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
                 context.Rip - ring->module_base < u64{1} << 28) ||
                record.ExceptionCode == 0x20474343) {
                CONTEXT walk = context;
                for (u64& caller : entry.callers) {
                    DWORD64 image{};
                    auto* const function = RtlLookupFunctionEntry(walk.Rip, &image, nullptr);
                    if (function == nullptr) {
                        break;
                    }
                    void* handler_data{};
                    DWORD64 frame{};
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, walk.Rip, function, &walk,
                                     &handler_data, &frame, nullptr);
                    caller = walk.Rip;
                }
            }
            return EXCEPTION_CONTINUE_SEARCH;
        });
    }
    /// Measurement: nx2_live.txt "test_c=<1000*r+100+n>" keeps n MiB of the processor's shared
    /// cache busy from an efficiency core, to see what cache space is worth to the emulator:
    /// reading them all r times per millisecond (0: as fast as it can).
    static void Pollute() {
        static std::atomic<bool> started{};
        if (Common::Nx2Live::Get(Common::Nx2Live::TestC) < 100 || started.exchange(true)) {
            return;
        }
        std::thread([] {
            SetThreadDescription(GetCurrentThread(), L"Nx2Pollute");
            std::vector<u64> memory(size_t{64} << 17, 1);
            volatile u64 sink = 0;
            for (;;) {
                const s64 value = Common::Nx2Live::Get(Common::Nx2Live::TestC);
                if (value < 100) {
                    Sleep(50);
                    continue;
                }
                const size_t words =
                    (std::min<size_t>)(static_cast<size_t>(value % 1000 - 100), 64) << 17;
                if (const s64 rate = value / 1000; rate > 0) {
                    static const s64 frequency = [] {
                        LARGE_INTEGER f;
                        QueryPerformanceFrequency(&f);
                        return static_cast<s64>(f.QuadPart);
                    }();
                    static s64 next = 0;
                    LARGE_INTEGER now;
                    QueryPerformanceCounter(&now);
                    if (now.QuadPart < next) {
                        continue;
                    }
                    next = now.QuadPart + frequency / (1000 * rate);
                }
                u64 sum = 0;
                if (words == 0) {
                    for (int i = 0; i < 100000; ++i) {
                        sum += static_cast<u64>(sink) + static_cast<u64>(i);
                    }
                }
                for (size_t i = 0; i < words; i += 8) {
                    sum += memory[i];
                }
                sink = sum;
            }
        }).detach();
    }
    /// Measurement: nx2_live.txt "test_g=<n>": the pages the process touches in n frames, to
    /// log\pages.bin. The working set is emptied at a frame's end; what is back in it n frames
    /// later was touched. The process stops for about a second while it is read.
    /// v433: the driver keeps a block of some 2 MiB for each pipeline it has built (NVIDIA 595: 8.3 GiB
    /// for the 3725 of a saved cache), hardly read again. On a 16 GiB machine that left nothing for
    /// the game: Windows took its textures out of memory instead, and entering Hyrule Field read
    /// them back from the disk for 20 s, with frames of 2 s. Each such block is taken out of the
    /// working set once, ten seconds or more after it appeared; what is used comes right back.
    /// EDEN_NX2_TRIM=0: never.
    static void TrimIdleBlocks() {
        static const bool wanted = [] {
            const char* const value = std::getenv("EDEN_NX2_TRIM");
            return value == nullptr || value[0] != '0';
        }();
        MEMORYSTATUSEX host{};
        host.dwLength = sizeof(host);
        if (!wanted || !GlobalMemoryStatusEx(&host) || host.ullAvailPhys > (u64{6} << 30)) {
            return;
        }
        struct Block {
            u64 committed{};
            std::vector<std::pair<void*, size_t>> parts;
        };
        std::map<u64, Block> blocks;
        MEMORY_BASIC_INFORMATION info{};
        for (u64 at = 0; VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) != 0;
             at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize) {
            if (info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
                info.Protect == PAGE_READWRITE) {
                Block& block = blocks[reinterpret_cast<u64>(info.AllocationBase)];
                block.committed += info.RegionSize;
                block.parts.emplace_back(info.BaseAddress, info.RegionSize);
            }
        }
        static std::map<u64, std::pair<u64, bool>> known; // base -> committed size, trimmed
        std::map<u64, std::pair<u64, bool>> now;
        u64 bytes = 0, slice = 0;
        size_t trimmed = 0;
        for (const auto& [base, block] : blocks) {
            if (block.committed < (u64{1} << 20) || block.committed > (u64{16} << 20)) {
                continue;
            }
            const auto before = known.find(base);
            const bool same = before != known.end() && before->second.first == block.committed;
            bool done = same && before->second.second;
            if (same && !done) {
                for (const auto& [address, size] : block.parts) {
                    VirtualUnlock(address, size); // Not locked: takes it out of the working set.
                }
                done = true;
                ++trimmed;
                bytes += block.committed;
                if ((slice += block.committed) >= (u64{16} << 20)) {
                    slice = 0;
                    Sleep(1);
                }
            }
            now.emplace(base, std::pair{block.committed, done});
        }
        known = std::move(now);
        if (trimmed != 0) {
            MEMORYSTATUSEX after{};
            after.dwLength = sizeof(after);
            GlobalMemoryStatusEx(&after);
            LOG_INFO(Common, "Idle blocks: {} of {} MiB taken out of memory, {} -> {} MiB free",
                     trimmed, bytes >> 20, host.ullAvailPhys >> 20, after.ullAvailPhys >> 20);
        }
    }
    /// EDEN_NX2_ALLOC_TRACE=1 (diagnostic): who asks Windows for blocks of about 2 MiB. Every loaded
    /// module's imports of HeapAlloc, RtlAllocateHeap and VirtualAlloc go through here.
    struct AllocTrace {
        static inline void*(WINAPI* heap)(HANDLE, DWORD, SIZE_T){};
        static inline void*(WINAPI* virt)(void*, SIZE_T, DWORD, DWORD){};
        static inline std::atomic<u32> count{};
        static void Note(const char* what, SIZE_T size) {
            if (size < 0x1f0000 || size > 0x210000) {
                return;
            }
            const u32 n = count.fetch_add(1);
            if (n != 3 && n != 40 && n != 400 && n != 401 && n != 1500 && n != 3000) {
                return;
            }
            std::array<void*, 40> frames{};
            const USHORT found = RtlCaptureStackBackTrace(1, static_cast<DWORD>(frames.size()),
                                                          frames.data(), nullptr);
            std::string text;
            for (USHORT i = 0; i < found; ++i) {
                HMODULE module{};
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCWSTR>(frames[i]), &module);
                char path[MAX_PATH]{};
                GetModuleFileNameA(module, path, MAX_PATH);
                const char* const name = std::strrchr(path, '\\');
                text += fmt::format(" {}+{:x}", name ? name + 1 : "?",
                                    reinterpret_cast<u64>(frames[i]) - reinterpret_cast<u64>(module));
            }
            LOG_INFO(Common, "Alloc trace #{}: {} {} KiB:{}", n, what, size >> 10, text);
        }
        static void* WINAPI Heap(HANDLE handle, DWORD flags, SIZE_T size) {
            Note("heap", size);
            return heap(handle, flags, size);
        }
        static void* WINAPI Virtual(void* at, SIZE_T size, DWORD type, DWORD protection) {
            Note("virtual", size);
            return virt(at, size, type, protection);
        }
        static void Install() {
            static const bool wanted = std::getenv("EDEN_NX2_ALLOC_TRACE") != nullptr;
            if (!wanted) {
                return;
            }
            const auto ntdll = GetModuleHandleW(L"ntdll.dll");
            const auto base_dll = GetModuleHandleW(L"kernelbase.dll");
            heap = reinterpret_cast<decltype(heap)>(
                reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlAllocateHeap")));
            virt = reinterpret_cast<decltype(virt)>(
                reinterpret_cast<void*>(GetProcAddress(base_dll, "VirtualAlloc")));
            const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
            MODULEENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            u32 patched = 0;
            for (BOOL more = Module32FirstW(snapshot, &entry); more;
                 more = Module32NextW(snapshot, &entry)) {
                auto* const base = entry.modBaseAddr;
                if (entry.hModule == ntdll) {
                    continue;
                }
                const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
                    base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
                const auto& directory =
                    nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
                auto** const slots = reinterpret_cast<void**>(base + directory.VirtualAddress);
                for (size_t i = 0; directory.VirtualAddress != 0 && i < directory.Size / 8; ++i) {
                    void* wanted_function = nullptr;
                    if (slots[i] == reinterpret_cast<void*>(heap)) {
                        wanted_function = reinterpret_cast<void*>(&Heap);
                    } else if (slots[i] == reinterpret_cast<void*>(virt) &&
                               entry.hModule != base_dll) {
                        wanted_function = reinterpret_cast<void*>(&Virtual);
                    } else {
                        continue;
                    }
                    DWORD before{};
                    if (VirtualProtect(&slots[i], 8, PAGE_READWRITE, &before)) {
                        slots[i] = wanted_function;
                        VirtualProtect(&slots[i], 8, before, &before);
                        ++patched;
                    }
                }
            }
            CloseHandle(snapshot);
            LOG_INFO(Common, "Alloc trace: {} imports", patched);
        }
    };
    /// nx2_live.txt "test_g=1": what the process holds, by kind, without stopping it.
    static void MemoryMap() {
        struct Kind {
            u64 committed{}, held{};
            u32 regions{};
        };
        std::map<std::string, Kind> kinds;
        constexpr size_t Batch = 16384;
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> query(Batch);
        std::vector<std::tuple<u64, u64, std::string>> named;
        {
            std::scoped_lock lock{Common::Nx2Regions::g_mutex};
            for (const auto& region : Common::Nx2Regions::g_regions) {
                named.emplace_back(region.begin, region.end, region.name);
            }
        }
        std::map<u64, std::pair<u64, u64>> allocations; // private: base -> committed, held
        MEMORY_BASIC_INFORMATION info{};
        for (u64 at = 0; VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) != 0;
             at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize) {
            if (info.State != MEM_COMMIT) {
                continue;
            }
            const u64 base = reinterpret_cast<u64>(info.BaseAddress);
            const size_t total = info.RegionSize / 4096;
            u64 held = 0;
            for (size_t done = 0; done < total;) {
                const size_t count = (std::min)(Batch, total - done);
                for (size_t i = 0; i < count; ++i) {
                    query[i].VirtualAddress = reinterpret_cast<void*>(base + (done + i) * 4096);
                }
                K32QueryWorkingSetEx(GetCurrentProcess(), query.data(),
                                     static_cast<DWORD>(count * sizeof(query[0])));
                for (size_t i = 0; i < count; ++i) {
                    held += query[i].VirtualAttributes.Valid;
                }
                done += count;
            }
            std::string name;
            u64 smallest = ~u64{0};
            for (const auto& [begin, end, text] : named) {
                if (base >= begin && base < end && end - begin < smallest) {
                    smallest = end - begin;
                    name = text;
                }
            }
            if (name.empty()) {
                name = info.Type == MEM_IMAGE    ? "programs and libraries"
                       : info.Type == MEM_MAPPED ? "mapped"
                       : (info.Protect & PAGE_WRITECOMBINE) != 0 ? "private, write combined"
                                                                 : "private";
                if (info.Type == MEM_PRIVATE && (info.Protect & PAGE_WRITECOMBINE) == 0) {
                    auto& [c, h] = allocations[reinterpret_cast<u64>(info.AllocationBase)];
                    c += info.RegionSize;
                    h += held * 4096;
                }
            }
            Kind& kind = kinds[name];
            kind.committed += info.RegionSize;
            kind.held += held * 4096;
            ++kind.regions;
        }
        for (const auto& [name, kind] : kinds) {
            if (kind.committed >= (u64{8} << 20)) {
                LOG_INFO(Common, "Memory map: {:32} {:6} MiB committed, {:6} MiB held, {} regions",
                         name, kind.committed >> 20, kind.held >> 20, kind.regions);
            }
        }
        std::vector<std::tuple<u64, u64, u64>> largest;
        std::array<std::array<u64, 3>, 5> sizes{}; // count, committed, held; <1, <16, <64, <256, more
        for (const auto& [base, sums] : allocations) {
            const u64 mib = sums.first >> 20;
            auto& size = sizes[mib < 1 ? 0 : mib < 16 ? 1 : mib < 64 ? 2 : mib < 256 ? 3 : 4];
            ++size[0];
            size[1] += sums.first;
            size[2] += sums.second;
            largest.emplace_back(sums.second, sums.first, base);
        }
        std::ranges::sort(largest, std::greater{});
        std::string text;
        for (const auto& size : sizes) {
            text += fmt::format(" {}: {}/{} MiB;", size[0], size[2] >> 20, size[1] >> 20);
        }
        std::map<u64, u32> exact;
        for (const auto& [base, sums] : allocations) {
            if (sums.first >= (u64{1} << 20) && sums.first < (u64{16} << 20)) {
                ++exact[sums.first >> 12];
            }
        }
        std::vector<std::pair<u32, u64>> common;
        for (const auto& [pages, count] : exact) {
            common.emplace_back(count, pages);
        }
        std::ranges::sort(common, std::greater{});
        std::string counts;
        for (size_t i = 0; i < common.size() && i < 16; ++i) {
            counts += fmt::format(" {}x{}", common[i].first, common[i].second * 4);
        }
        LOG_INFO(Common, "Memory map: commonest private blocks (count x KiB):{}", counts);
        LOG_INFO(Common, "Memory map: private by size (under 1, 16, 64, 256 MiB, more):{}", text);
        text.clear();
        for (size_t i = 0; i < largest.size() && i < 24; ++i) {
            text += fmt::format(" {:x}:{}/{}", std::get<2>(largest[i]), std::get<0>(largest[i]) >> 20,
                                std::get<1>(largest[i]) >> 20);
        }
        LOG_INFO(Common, "Memory map: largest private (held/committed MiB):{}", text);
    }
    static void TouchedPages() {
        static s64 seen = -1;
        const s64 frames = Common::Nx2Live::Get(Common::Nx2Live::TestG);
        if (frames <= 0 || frames == seen) {
            seen = frames;
            return;
        }
        seen = frames;
        if (frames == 1) {
            MemoryMap();
            return;
        }
        struct Head {
            u64 base, size, allocation, info; // info: type, protection
            u64 first, count;                 // in the pages
        };
        constexpr size_t MaxPages = size_t{1} << 23, MaxHeads = size_t{1} << 19, Batch = 65536;
        const auto allocate = [](size_t size) {
            void* const p = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            std::memset(p, 0, size);
            return p;
        };
        auto* const pages = static_cast<u64*>(allocate(MaxPages * sizeof(u64)));
        auto* const heads = static_cast<Head*>(allocate(MaxHeads * sizeof(Head)));
        auto* const query = static_cast<PSAPI_WORKING_SET_EX_INFORMATION*>(
            allocate(Batch * sizeof(PSAPI_WORKING_SET_EX_INFORMATION)));
        std::vector<HANDLE> threads;
        {
            const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            for (BOOL found = Thread32First(snapshot, &entry); found;
                 found = Thread32Next(snapshot, &entry)) {
                if (entry.th32OwnerProcessID == GetCurrentProcessId() &&
                    entry.th32ThreadID != GetCurrentThreadId()) {
                    if (const HANDLE thread =
                            OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID)) {
                        threads.push_back(thread);
                    }
                }
            }
            CloseHandle(snapshot);
        }
        const auto wait_frames = [](u64 count) {
            const u64 start = Common::Nx2Live::g_frames.load();
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{2};
            while (Common::Nx2Live::g_frames.load() < start + count &&
                   std::chrono::steady_clock::now() < limit) {
                SwitchToThread();
            }
        };
        const HANDLE process = GetCurrentProcess();
        K32EmptyWorkingSet(process);
        wait_frames(2);
        K32EmptyWorkingSet(process);
        const auto begin = std::chrono::steady_clock::now();
        wait_frames(static_cast<u64>(frames));
        for (const HANDLE thread : threads) {
            SuspendThread(thread);
        }
        // (Nothing may allocate or log from here on: a stopped thread can hold any lock.)
        const auto stopped = std::chrono::steady_clock::now();
        size_t page_count = 0, head_count = 0;
        MEMORY_BASIC_INFORMATION info{};
        for (u64 at = 0; VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) != 0;
             at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize) {
            const u64 base = reinterpret_cast<u64>(info.BaseAddress);
            if (info.State != MEM_COMMIT || info.AllocationBase == pages ||
                info.AllocationBase == heads || info.AllocationBase == query) {
                continue;
            }
            const size_t total = info.RegionSize / 4096;
            const size_t first = page_count;
            for (size_t done = 0; done < total;) {
                const size_t count = (std::min)(Batch, total - done);
                for (size_t i = 0; i < count; ++i) {
                    query[i].VirtualAddress = reinterpret_cast<void*>(base + (done + i) * 4096);
                }
                K32QueryWorkingSetEx(process, query,
                                     static_cast<DWORD>(count * sizeof(query[0])));
                for (size_t i = 0; i < count && page_count < MaxPages; ++i) {
                    if (query[i].VirtualAttributes.Valid) {
                        pages[page_count++] = base + (done + i) * 4096;
                    }
                }
                done += count;
            }
            if (page_count != first && head_count < MaxHeads) {
                heads[head_count++] = {base,
                                       info.RegionSize,
                                       reinterpret_cast<u64>(info.AllocationBase),
                                       static_cast<u64>(info.Type) << 32 | info.Protect,
                                       first,
                                       page_count - first};
            }
        }
        for (const HANDLE thread : threads) {
            ResumeThread(thread);
            CloseHandle(thread);
        }
        const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "pages.bin";
        if (std::FILE* f = _wfopen(path.c_str(), L"wb")) {
            const u64 counts[2]{head_count, page_count};
            std::fwrite(counts, sizeof(counts), 1, f);
            std::fwrite(heads, sizeof(Head), head_count, f);
            std::fwrite(pages, sizeof(u64), page_count, f);
            std::scoped_lock lock{Common::Nx2Regions::g_mutex};
            for (const auto& region : Common::Nx2Regions::g_regions) {
                std::fprintf(f, "%llx %llx %s\n", static_cast<unsigned long long>(region.begin),
                             static_cast<unsigned long long>(region.end), region.name.c_str());
            }
            const u64 module_base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
            std::fprintf(f, "%llx %llx eglantine.exe\n",
                         static_cast<unsigned long long>(module_base),
                         static_cast<unsigned long long>(module_base + (u64{128} << 20)));
            std::fclose(f);
        }
        LOG_INFO(Common, "Pages touched in {} frames ({:.1f} ms): {} in {} regions", frames,
                 std::chrono::duration<double, std::milli>(stopped - begin).count(), page_count,
                 head_count);
        VirtualFree(pages, 0, MEM_RELEASE);
        VirtualFree(heads, 0, MEM_RELEASE);
        VirtualFree(query, 0, MEM_RELEASE);
    }
    void ReadPin() {
        ReadLive();
        Pollute();
        TouchedPages();
        const char* v = std::getenv("EDEN_NX2_PQ_PIN");
        std::string text = v != nullptr && v[0] != 0 ? v : "1b";
        if (const char* live = std::getenv("EDEN_NX2_LAYOUT_LIVE");
            live != nullptr && live[0] == '1') {
            std::ifstream file{Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) /
                               "nx2_layout.txt"};
            std::string line;
            if (file && std::getline(file, line) && !line.empty()) {
                text = line;
            }
        }
        const bool possible = uniform.empty() && performance.size() >= 6 && Second(0) != 0 && Second(1) != 0 &&
                              Second(2) != 0 && Second(3) != 0 && Second(4) != 0;
        const char most = efficiency.size() >= 4 ? '7' : '2';
        const int wanted = !uniform.empty() ? (text[0] != '0' ? 1 : 0)
                           : possible && text[0] >= '1' && text[0] <= most ? text[0] - '0' : 0;
        const char worker_wanted = text.size() > 1 ? text[1] : 'b';
        if (wanted != pin || worker_wanted != pin_worker || !pin_logged) {
            pin = wanted;
            pin_worker = worker_wanted;
            pin_logged = true;
            LOG_INFO(Common, "NX2 hybrid CPU layout: pinned cores {} (Vulkan worker {})", pin,
                     pin_worker);
        }
    }
    u64 Mask(std::wstring_view name) const {
        // "Pre-compile Shaders": no game runs beside, so every processor (it had 7 of 16).
        if (name.substr(0, 12) == L"VkPrecompile") {
            DWORD_PTR allowed{}, system{};
            return GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) ? u64{allowed}
                                                                                  : u64{0};
        }
        constexpr std::wstring_view prefix = L"CPUCore_";
        const bool emulated = name.substr(0, prefix.size()) == prefix && name.size() > prefix.size();
        const size_t core = emulated ? static_cast<size_t>(name[prefix.size()] - L'0') : 99;
        if (!uniform.empty()) {
            return UniformMask(name, emulated, core);
        }
        if (cores_first && performance.size() >= 6) {
            // v234 "pc": each emulated core alone on the first hardware thread of performance
            // cores 0-5; the GPU back and front on the second hardware threads of cores 5 and 4;
            // the Vulkan worker and the fencing thread on those of cores 0-3; the rest (timing,
            // shader workers) on the efficiency cores. Ocarina of Time's frame is set by its job
            // workers (6 emulated cores ~90% busy), not by the GPU back.
            const auto second = [&](size_t i) { return performance[i] & ~Low(performance[i]); };
            if (emulated && core < 6) {
                return Low(performance[core]);
            }
            if (name == L"GPUBack" || name == L"GPURender") {
                return second(5) != 0 ? second(5) : others;
            }
            if (name == L"GPU") {
                return second(4) != 0 ? second(4) : others;
            }
            const u64 low_seconds = second(0) | second(1) | second(2) | second(3);
            if (name == L"VulkanWorker" || name.substr(0, 10) == L"GPUFencing") {
                return low_seconds != 0 ? low_seconds : others;
            }
            return others;
        }
        if (!gpu_mode) {
            return emulated && core < performance.size() ? performance[core] : others;
        }
        // "pg": the GPU back thread gets performance core 5 to itself; emulated cores 0-4 the
        // first hardware thread of performance cores 0-4; emulated core 5 and the other GPU
        // threads the second hardware threads of those; the rest the efficiency cores.
        u64 siblings = 0;
        for (size_t i = 0; i < 5; ++i) {
            siblings |= performance[i] & ~Low(performance[i]);
        }
        if (siblings == 0) {
            siblings = others;
        }
        if (front_shares_back) {
            // "pf": the GPU front gets performance core 5's second hardware thread, beside the
            // back on its first, instead of sharing a core with an emulated core.
            if (name == L"GPUBack" || name == L"GPURender") {
                return Low(performance[5]);
            }
            if (name == L"GPU") {
                return performance[5] & ~Low(performance[5]);
            }
        }
        if (front_own_core) {
            // v136 "pq": the back on performance core 5, the front on core 4, both alone;
            // emulated cores 0-3 on the first hardware threads of cores 0-3, emulated cores 4-5
            // and the Vulkan worker on their second ones.
            // v173: EDEN_NX2_PQ_SIB lists the performance cores whose second hardware threads
            // take emulated cores 4-5 and the Vulkan worker (default "0123"). "23" leaves the
            // cores of emulated cores 0 and 1 (Ocarina of Time's main thread, 85% busy) whole.
            static const std::string sib_list = [] {
                const char* v = std::getenv("EDEN_NX2_PQ_SIB");
                return std::string{v != nullptr && v[0] != 0 ? v : "0123"};
            }();
            u64 second = 0;
            for (size_t i = 0; i < 4; ++i) {
                if (sib_list.find(static_cast<char>('0' + i)) != std::string::npos) {
                    second |= performance[i] & ~Low(performance[i]);
                }
            }
            if (second == 0) {
                second = others;
            }
            if (name == L"GPUBack" || name == L"GPURender") {
                return performance[5];
            }
            if (name == L"GPU") {
                return pin == 5 || pin == 7 ? efficiency[0]
                       : pin == 6           ? Second(5)
                                            : performance[4];
            }
            if (emulated) {
                // v162: EDEN_NX2_PQ_EMU45=f puts emulated cores 4-5 on the front's core's second
                // hardware thread (performance core 4), so cores 0-3 (the game's main thread
                // and its workers) keep their physical cores to themselves but for the Vulkan
                // worker; =g on the second hardware threads of cores 4 and 5 (the back's too).
                static const char emu45 = [] {
                    const char* v = std::getenv("EDEN_NX2_PQ_EMU45");
                    return v != nullptr ? v[0] : 's';
                }();
                if (core >= 4 && performance.size() > 5) {
                    const u64 front_second = performance[4] & ~Low(performance[4]);
                    const u64 back_second = performance[5] & ~Low(performance[5]);
                    if (emu45 == 'f' && front_second != 0) {
                        return front_second;
                    }
                    if (emu45 == 'g' && (front_second | back_second) != 0) {
                        return front_second | back_second;
                    }
                }
                if (pin != 0 && core < 6) {
                    return PinnedMask(core);
                }
                return core < 4 ? Low(performance[core]) : second;
            }
            if (pin != 0 && (name == L"VulkanWorker" || name.substr(0, 10) == L"GPUFencing")) {
                const u64 seconds = pin == 3 || pin == 4 ? Second(2) | Second(3) : Second(0) | Second(1);
                const u64 rest = Others();
                const u64 mask = pin_worker == 'm'   ? seconds
                                 : pin_worker == 'f' ? Second(4)
                                 : pin_worker == 'e' ? rest
                                                     : (seconds | rest);
                return name == L"VulkanWorker" ? mask : mask | rest;
            }
            // EDEN_NX2_PQ_WORKER: where the Vulkan worker and the fencing thread go
            // (s = second hardware threads, e = efficiency cores, b = both).
            static const char worker_place = [] {
                const char* v = std::getenv("EDEN_NX2_PQ_WORKER");
                return v != nullptr ? v[0] : 's';
            }();
            // v161: f = the front's core's second hardware thread (performance core 4).
            const u64 front_second = performance.size() > 4
                                         ? performance[4] & ~Low(performance[4])
                                         : u64{0};
            const u64 worker_mask =
                worker_place == 'e'   ? others
                : worker_place == 'b' ? (second | others)
                : worker_place == 'f' && front_second != 0 ? front_second
                                                           : second;
            // v163: EDEN_NX2_PQ_TIMING=f puts the core timing thread (guest timers and sleeps)
            // on the front's core's second hardware thread instead of the efficiency cores the
            // shader workers keep busy; =b on the back's.
            if (name == L"HostTiming") {
                static const char timing_place = [] {
                    const char* v = std::getenv("EDEN_NX2_PQ_TIMING");
                    return v != nullptr ? v[0] : 'e';
                }();
                if (performance.size() > 5) {
                    const u64 front_second = performance[4] & ~Low(performance[4]);
                    const u64 back_second = performance[5] & ~Low(performance[5]);
                    if (timing_place == 'f' && front_second != 0) {
                        return front_second;
                    }
                    if (timing_place == 'b' && back_second != 0) {
                        return back_second;
                    }
                }
            }
            if (name.substr(0, 10) == L"GPUFencing") {
                return worker_mask | others;
            }
            if (name == L"VulkanWorker") {
                return worker_mask;
            }
            // v166: EDEN_NX2_PQ_OTHERS_PLUS=1: the shader and pipeline workers may also use the
            // second hardware threads of the front's and the back's cores (driver pipeline builds
            // took 9-40 s on the 4 efficiency cores in a new area). The timing thread stays off them
            // (beside the front it halved the frame rate).
            static const bool others_plus = [] {
                const char* v = std::getenv("EDEN_NX2_PQ_OTHERS_PLUS");
                return v != nullptr && v[0] == '1';
            }();
            // v350: the pipeline parts and whole pipelines built ahead or again (two threads each,
            // no frame waits for them) keep off the front's and the back's cores: entering an area,
            // they ran beside both all the time. EDEN_NX2_PQ_PARTS=0: as the other workers.
            static const bool parts_aside = [] {
                const char* v = std::getenv("EDEN_NX2_PQ_PARTS");
                return v == nullptr || v[0] != '0';
            }();
            if (parts_aside && (name.substr(0, 21) == L"VkPipelineLibraryPart" ||
                                name.substr(0, 18) == L"VkPipelineOptimize")) {
                return Others();
            }
            // v354: EDEN_NX2_PQ_BUILD: where the threads that build the pipelines a frame waits for
            // may run besides (all below normal priority): 1 = the second hardware threads of
            // cores 2 and 3 too, 2 = every core's (default: a new area was built in half the time,
            // frames 14.2 -> 15.0 ms meanwhile), 3 = anywhere (21 ms).
            static const int build_place = [] {
                const char* v = std::getenv("EDEN_NX2_PQ_BUILD");
                return v != nullptr ? std::atoi(v) : 2;
            }();
            if (build_place != 0 && performance.size() > 5 &&
                (name.substr(0, 17) == L"VkPipelineBuilder" ||
                 name.substr(0, 20) == L"VkPipelineTranslator")) {
                u64 mask = Others();
                for (size_t i = build_place == 1 ? 2 : 0; i < 6; ++i) {
                    mask |= build_place == 3 ? performance[i]
                                             : performance[i] & ~Low(performance[i]);
                }
                return mask;
            }
            if (others_plus && name != L"HostTiming" && performance.size() > 5) {
                return pin >= 5 ? Others() | (pin == 6 ? u64{0} : Second(5))
                                : Others() | (performance[4] & ~Low(performance[4])) |
                       (performance[5] & ~Low(performance[5]));
            }
            return Others();
        }
        if (name == L"GPUBack" || name == L"GPURender") {
            return performance[5];
        }
        if (emulated) {
            return core < 5 ? Low(performance[core]) : siblings;
        }
        if (name == L"GPU" && !has_back) {
            // Without the split, the GPU thread does all of the GPU work: the core of its own.
            return performance[5];
        }
        if (name.substr(0, 10) == L"GPUFencing") {
            // It holds the buffer cache lock while it writes downloads: on the busy siblings only,
            // behind time-critical emulated cores, it waited 50-400 ms for a turn with the lock
            // held (Ocarina of Time), and the GPU back thread with it. The efficiency cores are
            // mostly idle.
            return siblings | others;
        }
        if (name == L"GPU" || name == L"VulkanWorker") {
            return siblings;
        }
        return others;
    }
    bool gpu_mode{};
    bool front_shares_back{};
    bool front_own_core{};
    bool cores_first{};
    bool has_back{};
    int pin{};
    char pin_worker{'b'};
    bool pin_logged{};
    /// Every thread of this process: `visit(handle, name)`. Only this process's (v413): the snapshot
    /// used before lists all the threads of Windows, 8% of a core of a laptop once a second.
    template <typename Visit>
    static void ForEachThread(Visit&& visit) {
        using NextThread = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
        static const auto next = reinterpret_cast<NextThread>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread")));
        if (next == nullptr) {
            return;
        }
        HANDLE thread = nullptr;
        for (;;) {
            HANDLE found = nullptr;
            const LONG status =
                next(GetCurrentProcess(), thread,
                     THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_INFORMATION, 0, 0, &found);
            if (thread != nullptr) {
                CloseHandle(thread);
            }
            if (status < 0) {
                return;
            }
            thread = found;
            PWSTR text{};
            GetThreadDescription(thread, &text);
            visit(thread, text != nullptr ? std::wstring_view{text} : std::wstring_view{});
            if (text != nullptr) {
                LocalFree(text);
            }
        }
    }
    void Apply() {
        // EDEN_NX2_CPU_LAYOUT applies to every title (it follows the host CPU, not the game).
        // Whether the split GPU thread runs decides where "GPU" goes: as seen a second before.
        bool back = false;
        // The placement was made for what Switch 2 games run: with a game of the first Switch (few
        // threads, each waiting for the last one) Pokemon FireRed ran at 50 frames a second instead
        // of 60. Its threads go where Windows puts them.
        const bool placed = Settings::CurrentProgramIsSwitch2();
        DWORD_PTR everywhere{}, system{};
        GetProcessAffinityMask(GetCurrentProcess(), &everywhere, &system);
        ForEachThread([&](HANDLE thread, std::wstring_view name) {
            back |= name == L"GPUBack";
            u64 mask = Mask(name);
            if (!placed && mask != 0) {
                mask = static_cast<u64>(everywhere);
            }
            GROUP_AFFINITY current{};
            if (mask != 0 && GetThreadGroupAffinity(thread, &current) && current.Group == 0 &&
                static_cast<u64>(current.Mask) != mask) {
                // The thread's CPU sets (SetCurrentThreadToPerformanceCores) would keep it off
                // the efficiency cores: clear them so the affinity decides.
                if (placed) {
                    SetThreadSelectedCpuSets(thread, nullptr, 0);
                }
                SetThreadAffinityMask(thread, static_cast<DWORD_PTR>(mask));
            }
        });
        has_back = back;
    }

    std::vector<u64> performance;
    std::vector<u64> efficiency;
    std::vector<u64> uniform; ///< Set on a CPU of equal cores, which UniformMask lays out.
    u64 others{};
    std::mutex mutex;
    std::condition_variable_any condition;
    std::jthread worker;
};

// v176: the name of the export with the highest address at or below `address` in `module`
// (parsed from its in-memory export directory), with the offset past it.
static std::string NearestExport(HMODULE module, u64 address) {
    const auto* const base = reinterpret_cast<const u8*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return "?";
    }
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0) {
        return "?";
    }
    const auto* const exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    const auto* const functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    const auto* const names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* const ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const u64 rva = address - reinterpret_cast<u64>(base);
    u64 best_rva = 0;
    const char* best = nullptr;
    for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
        const u64 f = functions[ordinals[i]];
        if (f <= rva && f > best_rva) {
            best_rva = f;
            best = reinterpret_cast<const char*>(base + names[i]);
        }
    }
    if (best == nullptr) {
        return "?";
    }
    return fmt::format("{}+{:x}", best, rva - best_rva);
}

// EDEN_NX2_SAMPLE=<thread name> (e.g. GPUBack): a sampling profiler. About 1000 times a second the
// thread is suspended, its instruction pointer and three callers are read (unwinding with the
// image's .pdata), and it resumes; nothing is allocated while it is stopped. Every 10 s the top
// image offsets are logged (self time, and time including callees), for the build's link map.
// v217: function tables read from each loaded image's exception directory, so the sampler can
// unwind a suspended thread without RtlLookupFunctionEntry, GetModuleHandleEx or the heap (each
// takes a lock the stopped thread may hold: the sampler froze the emulator at boot and with
// rejected compute shaders, whose C++ exceptions unwind under those locks).
class SamplerUnwindTables {
public:
    struct Image {
        u64 base;
        u64 size;
        const RUNTIME_FUNCTION* table;
        u32 count;
    };
    /// Not while a thread is suspended: allocates.
    void Refresh() {
        std::vector<Image> fresh;
        fresh.reserve(256);
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL found = Module32FirstW(snapshot, &entry); found;
             found = Module32NextW(snapshot, &entry)) {
            const u64 base = reinterpret_cast<u64>(entry.modBaseAddr);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
                continue;
            }
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE ||
                nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
                continue;
            }
            const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
            if (dir.VirtualAddress == 0 || dir.Size < sizeof(RUNTIME_FUNCTION)) {
                continue;
            }
            fresh.push_back({base, entry.modBaseSize,
                             reinterpret_cast<const RUNTIME_FUNCTION*>(base + dir.VirtualAddress),
                             static_cast<u32>(dir.Size / sizeof(RUNTIME_FUNCTION))});
        }
        CloseHandle(snapshot);
        std::sort(fresh.begin(), fresh.end(),
                  [](const Image& a, const Image& b) { return a.base < b.base; });
        images = std::move(fresh);
    }
    /// Lock free: safe while a thread is suspended.
    const RUNTIME_FUNCTION* Lookup(u64 pc, u64& image_base) const {
        size_t lo = 0, hi = images.size();
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (images[mid].base + images[mid].size <= pc) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo == images.size() || pc < images[lo].base) {
            image_base = 0;
            return nullptr;
        }
        const Image& image = images[lo];
        image_base = image.base;
        const u32 rva = static_cast<u32>(pc - image.base);
        u32 a = 0, b = image.count;
        while (a < b) {
            const u32 mid = (a + b) / 2;
            const RUNTIME_FUNCTION& f = image.table[mid];
            if (f.EndAddress <= rva) {
                a = mid + 1;
            } else if (f.BeginAddress > rva) {
                b = mid;
            } else {
                return &f;
            }
        }
        return nullptr;
    }
    [[nodiscard]] bool Known(u64 pc) const {
        u64 base{};
        Lookup(pc, base);
        return base != 0;
    }

private:
    std::vector<Image> images;
};

class ThreadSampler {
    SamplerUnwindTables unwind_tables;

public:
    explicit ThreadSampler(std::wstring target_, int once_seconds_ = 0)
        : target{std::move(target_)}, once_seconds{once_seconds_} {
        worker = std::jthread([this](std::stop_token stop) { Run(stop); });
    }
    bool Done() const {
        return done.load(std::memory_order_relaxed);
    }

private:
    HANDLE Find() {
        const DWORD owner = GetCurrentProcessId();
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return nullptr;
        }
        HANDLE result = nullptr;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL found = Thread32First(snapshot, &entry); found && !result;
             found = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != owner) {
                continue;
            }
            const HANDLE thread =
                OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SUSPEND_RESUME |
                               THREAD_GET_CONTEXT,
                           FALSE, entry.th32ThreadID);
            if (thread == nullptr) {
                continue;
            }
            PWSTR text{};
            GetThreadDescription(thread, &text);
            if (text != nullptr && std::wstring_view{text} == target) {
                result = thread;
            } else {
                CloseHandle(thread);
            }
            if (text != nullptr) {
                LocalFree(text);
            }
        }
        CloseHandle(snapshot);
        return result;
    }

    // Per block: guest PC, host start (u64), host size, number of offsets (u32), the code, then
    // (offset, samples) pairs.
    static void WriteJitProfile(
        const std::string& path,
        const std::unordered_map<u64, std::pair<u64, std::map<u32, u32>>>& blocks) {
        std::FILE* const f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) {
            return;
        }
        for (const auto& [start, entry] : blocks) {
            const u64 end = Common::JitGuestMap::EndOf(start);
            if (end <= start || end - start > (1u << 20)) {
                continue;
            }
            const u32 head[2]{static_cast<u32>(end - start), static_cast<u32>(entry.second.size())};
            std::fwrite(&entry.first, 8, 1, f);
            std::fwrite(&start, 8, 1, f);
            std::fwrite(head, 4, 2, f);
            std::fwrite(reinterpret_cast<const void*>(start), 1, end - start, f);
            for (const auto& [offset, count] : entry.second) {
                const u32 pair[2]{offset, count};
                std::fwrite(pair, 4, 2, f);
            }
        }
        std::fclose(f);
    }

    // base, words, (depth, addresses...)*, then the modules as text: "base size name" lines.
    void WriteRawStacks(const std::vector<u64>& raw, u64 base) {
        if (raw.empty()) {
            return;
        }
        const std::string path =
            fmt::format("{}/stacks_{}.bin",
                        Common::FS::GetEdenPathString(Common::FS::EdenPath::LogDir),
                        std::string(target.begin(), target.end()));
        std::FILE* const f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) {
            return;
        }
        const u64 head[2]{base, raw.size()};
        std::fwrite(head, 8, 2, f);
        std::fwrite(raw.data(), 8, raw.size(), f);
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snapshot != INVALID_HANDLE_VALUE) {
            MODULEENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            for (BOOL found = Module32FirstW(snapshot, &entry); found;
                 found = Module32NextW(snapshot, &entry)) {
                const std::wstring_view wide{entry.szModule};
                std::string name(wide.size(), ' ');
                std::transform(wide.begin(), wide.end(), name.begin(),
                               [](wchar_t c) { return static_cast<char>(c); });
                std::fprintf(f, "%llx %lx %s\n",
                             static_cast<unsigned long long>(
                                 reinterpret_cast<u64>(entry.modBaseAddr)),
                             static_cast<unsigned long>(entry.modBaseSize), name.c_str());
            }
            CloseHandle(snapshot);
        }
        std::fclose(f);
    }

    void Run(std::stop_token stop) {
        SetThreadDescription(GetCurrentThread(), L"Nx2Sampler");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        timeBeginPeriodLike();
        const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
        HANDLE thread = nullptr;
        std::unordered_map<u64, u64> self, inclusive;
        std::unordered_map<std::string, u64> outside, outside_callers, outside_unwound, chains;
        std::unordered_map<u64, u64> guest_blocks;
        std::unordered_map<u64, std::map<u32, u64>> guest_offsets;
        // v302: host start of each sampled block -> its guest PC and sampled offsets (written with
        // the code to <EDEN_NX2_JIT_DUMP>/jit_profile_<thread>.bin).
        std::unordered_map<u64, std::pair<u64, std::map<u32, u32>>> host_blocks;
        // v306: every unwound stack of a one-off sampling, written to <log>/stacks_<thread>.bin.
        std::vector<u64> raw_stacks;
        std::vector<std::pair<std::chrono::steady_clock::time_point, std::string>> timeline;
        u64 samples = 0;
        auto last = std::chrono::steady_clock::now();
        auto last_refresh = std::chrono::steady_clock::now();
        unwind_tables.Refresh();
        // v256: EDEN_NX2_SAMPLE_GATE=<ms>: only sample while the GPU front has been waiting for
        // the back at least that long (Common::g_nx2_front_wait_start_ns): what the back does in
        // the frames where it holds everything up.
        static const long long gate_ms = [] {
            const char* value = std::getenv("EDEN_NX2_SAMPLE_GATE");
            return value != nullptr ? std::strtoll(value, nullptr, 10) : 0LL;
        }();
        static const bool spikes_only = std::getenv("EDEN_NX2_SAMPLE_SPIKES") != nullptr;
        unsigned spikes_seen = Common::g_nx2_spike_count.load();
        bool flush = false;
        std::chrono::steady_clock::time_point last_held{};
        auto last_gated = std::chrono::steady_clock::now();
        while (!stop.stop_requested()) {
            Sleep(1);
            if (thread == nullptr) {
                thread = Find();
                if (thread == nullptr) {
                    Sleep(500);
                    continue;
                }
            }
            // Negative: only while the back has had nothing to run for that long.
            // v518: EDEN_NX2_SAMPLE_SPIKES=1: all the time, and the timeline of each frame over
            // 38 ms is logged.
            if (gate_ms != 0 && !spikes_only) {
                const long long since =
                    (gate_ms > 0 ? Common::g_nx2_front_wait_start_ns
                                 : Common::g_nx2_back_wait_start_ns)
                        .load(std::memory_order_relaxed);
                const long long now_ns =
                    std::chrono::steady_clock::now().time_since_epoch().count();
                // v514: and for 300 ms after: a long frame is not all waits.
                const bool held = since != 0 && now_ns - since >= std::abs(gate_ms) * 1'000'000;
                if (!held && std::chrono::steady_clock::now() - last_held >=
                                 std::chrono::milliseconds{300}) {
                    // Reported once nothing was held up for 1.5 s, with one sample more.
                    if (samples == 0 || std::chrono::steady_clock::now() - last_gated <
                                            std::chrono::milliseconds{1500}) {
                        continue;
                    }
                    flush = true;
                } else {
                    last_gated = std::chrono::steady_clock::now();
                    last_held = held ? last_gated : last_held;
                }
            }
            std::array<u64, 24> frames{};
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                CloseHandle(thread);
                thread = nullptr;
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            u64 first_rsp{};
            // v159: emulated cores run JIT code that registers its own unwind tables: looking up
            // function entries while such a thread is stopped can deadlock (the sampler hung the
            // emulator). Take only the instruction pointer there, and classify it after resuming.
            const bool rip_only = target.rfind(L"CPUCore", 0) == 0;
            if (rip_only) {
                const bool got = GetThreadContext(thread, &ctx) != 0;
                ResumeThread(thread);
                if (!got) {
                    continue;
                }
                ++samples;
                const u64 rip = ctx.Rip;
                const u64 o = rip >= base && rip < base + 0x10000000 ? rip - base : 0;
                ++self[o];
                if (o == 0) {
                    HMODULE module{};
                    std::string name = "anon";
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           reinterpret_cast<LPCWSTR>(rip), &module)) {
                        wchar_t path[MAX_PATH]{};
                        const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
                        std::wstring wide(path, length);
                        const size_t slash = wide.find_last_of(L"\\/");
                        if (slash != std::wstring::npos) {
                            wide = wide.substr(slash + 1);
                        }
                        name.assign(wide.begin(), wide.end());
                        // v176: the nearest exported function below the address (system DLLs
                        // have no symbols here): tells waits, yields and exception dispatch apart.
                        name += "!" + NearestExport(module, rip);
                    }
                    ++outside[name];
                    if (name == "anon" && Common::JitGuestMap::Enabled()) {
                        if (const auto [start, pc] = Common::JitGuestMap::LookupWithStart(rip);
                            pc != 0) {
                            ++guest_blocks[pc];
                            // v239: where in the block's host code (with EDEN_NX2_JIT_DUMP, the
                            // offsets of the dumped blocks are written beside their code).
                            ++guest_offsets[pc][static_cast<u32>(rip - start)];
                            auto& host_block = host_blocks[start];
                            host_block.first = pc;
                            ++host_block.second[static_cast<u32>(rip - start)];
                        }
                    }
                }
                ++inclusive[o];
            }
            if (!rip_only) {
            // v217: while the thread is stopped: no locks, no heap. Own function tables, and a
            // copy of the top of its stack for the caller scan done after it resumes.
            std::array<u64, 512> stack_copy{};
            size_t stack_words = 0;
            u64 stack_end = 0;
            bool unknown_module = false;
            if (GetThreadContext(thread, &ctx)) {
                first_rsp = ctx.Rsp;
                MEMORY_BASIC_INFORMATION info{};
                if (VirtualQuery(reinterpret_cast<LPCVOID>(first_rsp), &info, sizeof(info)) &&
                    info.State == MEM_COMMIT) {
                    const u64 end = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
                    stack_end = end;
                    stack_words = std::min<u64>((end - first_rsp) / 8, stack_copy.size());
                    std::memcpy(stack_copy.data(), reinterpret_cast<const void*>(first_rsp),
                                stack_words * 8);
                }
                // Everything unwinding reads must lie on that stack: a register not set up yet, or
                // a wrong caller, sent it anywhere and crashed.
                const auto on_stack = [&](u64 address) {
                    return address >= first_rsp && address + 0x100 < stack_end;
                };
                for (size_t i = 0; i < frames.size(); ++i) {
                    frames[i] = ctx.Rip;
                    if (!on_stack(ctx.Rsp)) {
                        break;
                    }
                    DWORD64 image{};
                    auto* function =
                        const_cast<PRUNTIME_FUNCTION>(unwind_tables.Lookup(ctx.Rip, image));
                    if (image == 0) {
                        // JIT code or a module loaded since the last refresh: stop here.
                        unknown_module = true;
                        break;
                    }
                    if (function == nullptr) {
                        if (ctx.Rsp == 0) break;
                        ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                        ctx.Rsp += 8;
                    } else {
                        const auto* const unwind =
                            reinterpret_cast<const u8*>(image + function->UnwindData);
                        const u32 frame_register = unwind[3] & 15;
                        if (frame_register != 0 && !on_stack((&ctx.Rax)[frame_register])) {
                            break;
                        }
                        PVOID handler_data{};
                        DWORD64 establisher{};
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, function, &ctx,
                                         &handler_data, &establisher, nullptr);
                    }
                    if (ctx.Rip == 0) break;
                }
            }
            ResumeThread(thread);
            if (unknown_module && std::chrono::steady_clock::now() - last_refresh >
                                      std::chrono::seconds{2}) {
                last_refresh = std::chrono::steady_clock::now();
                unwind_tables.Refresh();
            }
            const auto offset = [base](u64 address) {
                return address >= base && address < base + 0x10000000 ? address - base : 0;
            };
            // Outside the executable: the module (or "anon": JIT code) and the first return
            // address into the executable found on the stack (read while the thread is stopped).
            if (frames[0] != 0 && offset(frames[0]) == 0) {
                HMODULE module{};
                std::string name = "anon";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(frames[0]), &module)) {
                    wchar_t path[MAX_PATH]{};
                    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
                    std::wstring wide(path, length);
                    const size_t slash = wide.find_last_of(L"\\/");
                    if (slash != std::wstring::npos) {
                        wide = wide.substr(slash + 1);
                    }
                    name.assign(wide.begin(), wide.end());
                }
                ++outside[name];
                // Unwound: the first frame back in the executable (exact through ntdll/ucrt).
                for (size_t i = 1; i < frames.size(); ++i) {
                    if (const u64 o = offset(frames[i]); o != 0) {
                        ++outside_unwound[name + ":" + fmt::format("{:x}", o)];
                        break;
                    }
                }
                for (size_t w = 0; w < stack_words; ++w) {
                    if (const u64 o = offset(stack_copy[w]); o != 0) {
                        ++outside_callers[name + ":" + fmt::format("{:x}", o)];
                        break;
                    }
                }
            }
            ++samples;
            ++self[offset(frames[0])];
            // Callers of hot functions: frame 0 and the next two frames in the executable.
            if (offset(frames[0]) != 0) {
                u64 c1 = 0, c2 = 0;
                for (size_t i = 1; i < frames.size(); ++i) {
                    const u64 o = offset(frames[i]);
                    if (o == 0) {
                        continue;
                    }
                    if (c1 == 0) {
                        c1 = o;
                    } else {
                        c2 = o;
                        break;
                    }
                }
                ++chains[fmt::format("{:x}<{:x}<{:x}", offset(frames[0]), c1, c2)];
            }
            if (gate_ms != 0 || spikes_only) { // v511: when each sample was taken, to follow a long frame
                std::string line;
                for (size_t i = 0; i < frames.size() && frames[i] != 0; ++i) {
                    if (const u64 o = offset(frames[i]); o != 0) {
                        line += fmt::format("{}{:x}", line.empty() ? "" : "<", o);
                    }
                }
                timeline.emplace_back(std::chrono::steady_clock::now(), std::move(line));
            }
            if (once_seconds > 0) {
                size_t depth = 0;
                while (depth < frames.size() && frames[depth] != 0) {
                    ++depth;
                }
                raw_stacks.push_back(depth);
                raw_stacks.insert(raw_stacks.end(), frames.begin(), frames.begin() + depth);
            }
            std::array<u64, 24> seen{};
            for (size_t i = 0; i < frames.size(); ++i) {
                const u64 o = offset(frames[i]);
                if (o == 0 || std::find(seen.begin(), seen.begin() + i, o) != seen.begin() + i) {
                    continue;
                }
                seen[i] = o;
                ++inclusive[o];
            }
            } // !rip_only
            if (spikes_only) {
                const auto now = std::chrono::steady_clock::now();
                if (const unsigned seen = Common::g_nx2_spike_count.load(); seen != spikes_seen) {
                    spikes_seen = seen;
                    const double span = Common::g_nx2_spike_us.load() / 1000.0 + 6.0;
                    std::string text;
                    for (const auto& [when, stack] : timeline) {
                        const double ago =
                            std::chrono::duration<double, std::milli>(now - when).count();
                        if (ago <= span) {
                            text += fmt::format(" {:.2f}:{}", ago, stack);
                        }
                    }
                    LOG_INFO(Common, "Sampler timeline (ms ago:frames):{}", text);
                    timeline.clear();
                } else if (timeline.size() > 1024) {
                    timeline.erase(timeline.begin(), timeline.begin() + 512);
                }
                inclusive.clear();
                self.clear();
                chains.clear();
                samples = 0;
                continue;
            }
            if (gate_ms != 0 ? !flush
                             : std::chrono::steady_clock::now() - last <
                                   std::chrono::seconds(once_seconds > 0 ? once_seconds : 10)) {
                continue;
            }
            flush = false;
            last = std::chrono::steady_clock::now();
            const bool finish = once_seconds > 0;
            const auto top = [](const std::unordered_map<u64, u64>& map, size_t count) {
                std::vector<std::pair<u64, u64>> v(map.begin(), map.end());
                std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
                std::string text;
                for (size_t i = 0; i < v.size() && i < count; ++i) {
                    text += fmt::format(" {:x}:{}", v[i].first, v[i].second);
                }
                return text;
            };
            LOG_INFO(Common, "Sampler [{}] ({} samples, base {:#x}) self:{}", std::string(target.begin(), target.end()), samples, base,
                     top(self, once_seconds > 0 ? 4000 : 150));
            LOG_INFO(Common, "Sampler inclusive:{}", top(inclusive, once_seconds > 0 ? 4000 : 150));
            {
                std::vector<std::pair<std::string, u64>> v(outside.begin(), outside.end());
                std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
                std::string text;
                for (size_t i = 0; i < v.size() && i < 12; ++i) {
                    text += fmt::format(" {}:{}", v[i].first, v[i].second);
                }
                std::vector<std::pair<std::string, u64>> c(outside_callers.begin(),
                                                           outside_callers.end());
                std::sort(c.begin(), c.end(), [](auto& a, auto& b) { return a.second > b.second; });
                std::string callers;
                for (size_t i = 0; i < c.size() && i < 30; ++i) {
                    callers += fmt::format(" {}:{}", c[i].first, c[i].second);
                }
                LOG_INFO(Common, "Sampler outside:{} | first callers:{}", text, callers);
                std::vector<std::pair<std::string, u64>> u(outside_unwound.begin(),
                                                           outside_unwound.end());
                std::sort(u.begin(), u.end(), [](auto& a, auto& b) { return a.second > b.second; });
                std::string unwound;
                for (size_t i = 0; i < u.size() && i < 40; ++i) {
                    unwound += fmt::format(" {}:{}", u[i].first, u[i].second);
                }
                LOG_INFO(Common, "Sampler outside unwound:{}", unwound);
                if (!guest_blocks.empty()) {
                    std::vector<std::pair<u64, u64>> g;
                    for (const auto& [pc, count] : guest_blocks) {
                        g.emplace_back(count, pc);
                    }
                    std::sort(g.rbegin(), g.rend());
                    std::string guest_text;
                    for (size_t i = 0; i < std::min<size_t>(g.size(), 120); ++i) {
                        guest_text += fmt::format(" {:x}:{}", g[i].second, g[i].first);
                    }
                    LOG_INFO(Common, "Sampler guest blocks ({} distinct):{}", g.size(), guest_text);
                    // v179: EDEN_NX2_JIT_DUMP=<dir>: the host code of the 24 hottest blocks.
                    if (const char* dir = std::getenv("EDEN_NX2_JIT_DUMP"); dir != nullptr) {
                        WriteJitProfile(fmt::format("{}/jit_profile_{}.bin", dir,
                                                    std::string(target.begin(), target.end())),
                                        host_blocks);
                        for (size_t i = 0; i < std::min<size_t>(g.size(), 80); ++i) {
                            const std::string path = fmt::format("{}/{:x}.bin", dir, g[i].second);
                            Common::JitGuestMap::DumpBlock(g[i].second, path.c_str());
                            const std::string off_path =
                                fmt::format("{}/{:x}.off", dir, g[i].second);
                            if (std::FILE* f = std::fopen(off_path.c_str(), "a")) {
                                for (const auto& [offset, count] : guest_offsets[g[i].second]) {
                                    std::fprintf(f, "%x %llu\n", offset,
                                                 static_cast<unsigned long long>(count));
                                }
                                std::fclose(f);
                            }
                        }
                    }
                    guest_blocks.clear();
                    guest_offsets.clear();
                    host_blocks.clear();
                }
                outside_unwound.clear();
                outside.clear();
                outside_callers.clear();
            }
            {
                std::vector<std::pair<std::string, u64>> v(chains.begin(), chains.end());
                std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
                std::string text;
                for (size_t i = 0; i < v.size() && i < 120; ++i) {
                    text += fmt::format(" {}:{}", v[i].first, v[i].second);
                }
                LOG_INFO(Common, "Sampler chains [{}]:{}", std::string(target.begin(), target.end()), text);
                chains.clear();
            }
            for (size_t i = 0; i < timeline.size(); i += 20) {
                std::string text;
                const auto now = std::chrono::steady_clock::now();
                for (size_t j = i; j < (std::min)(i + 20, timeline.size()); ++j) {
                    text += fmt::format(
                        " {:.2f}:{}",
                        std::chrono::duration<double, std::milli>(now - timeline[j].first).count(),
                        timeline[j].second);
                }
                LOG_INFO(Common, "Sampler timeline (ms ago:frames):{}", text);
            }
            timeline.clear();
            LogThreadTimes();
            self.clear();
            inclusive.clear();
            samples = 0;
            if (finish) {
                WriteRawStacks(raw_stacks, base);
                break;
            }
        }
        if (thread != nullptr) {
            CloseHandle(thread);
        }
        done.store(true, std::memory_order_relaxed);
    }

    // CPU time of every thread of the process since the previous log (percent of one core).
    void LogThreadTimes() {
        using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
        static const auto get_description = reinterpret_cast<GetDescription>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
        const auto now = std::chrono::steady_clock::now();
        const double wall = std::chrono::duration<double>(now - thread_times_at).count();
        thread_times_at = now;
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }
        const DWORD pid = GetCurrentProcessId();
        std::unordered_map<DWORD, u64> current;
        std::vector<std::pair<double, std::string>> rows;
        double total = 0;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != pid) {
                continue;
            }
            const HANDLE handle =
                OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
            if (handle == nullptr) {
                continue;
            }
            FILETIME created, exited, kernel, user;
            if (GetThreadTimes(handle, &created, &exited, &kernel, &user)) {
                const u64 k = u64{kernel.dwHighDateTime} << 32 | kernel.dwLowDateTime;
                const u64 u = u64{user.dwHighDateTime} << 32 | user.dwLowDateTime;
                current[entry.th32ThreadID] = k + u;
                const auto it = thread_times.find(entry.th32ThreadID);
                if (it != thread_times.end() && wall > 0) {
                    const double pct = static_cast<double>(k + u - it->second) * 1e-5 / wall;
                    total += pct;
                    if (pct >= 2.0) {
                        std::string name = fmt::format("tid{}", entry.th32ThreadID);
                        PWSTR wide = nullptr;
                        if (get_description != nullptr &&
                            SUCCEEDED(get_description(handle, &wide)) && wide != nullptr) {
                            if (wide[0] != 0) {
                                std::wstring w{wide};
                                name.assign(w.begin(), w.end());
                            }
                            LocalFree(wide);
                        }
                        rows.emplace_back(pct, std::move(name));
                    }
                }
            }
            CloseHandle(handle);
        }
        CloseHandle(snapshot);
        thread_times = std::move(current);
        std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string text;
        for (const auto& [pct, name] : rows) {
            text += fmt::format(" {}:{:.0f}%", name, pct);
        }
        LOG_INFO(Common, "Thread CPU (total {:.0f}%):{}", total, text);
    }
    std::unordered_map<DWORD, u64> thread_times;
    std::chrono::steady_clock::time_point thread_times_at = std::chrono::steady_clock::now();

    static void timeBeginPeriodLike() {
        // The 1 ms Sleep granularity the multimedia timer gives (winmm, loaded on demand).
        if (const HMODULE winmm = LoadLibraryW(L"winmm.dll")) {
            using Fn = UINT(WINAPI*)(UINT);
            if (const auto fn = reinterpret_cast<Fn>(GetProcAddress(winmm, "timeBeginPeriod"))) {
                fn(1);
            }
        }
    }

    std::wstring target;
    int once_seconds{};
    std::atomic<bool> done{false};
    std::jthread worker;
};

void SampleThreadFor(const std::string& name, int seconds) {
    // v126: one report after `seconds`, then the sampler ends (bridge command nx2_sample).
    static std::mutex mutex;
    static std::vector<std::unique_ptr<ThreadSampler>> samplers;
    std::scoped_lock lock{mutex};
    std::erase_if(samplers, [](const auto& s) { return s->Done(); });
    if (!samplers.empty()) {
        LOG_WARNING(Common, "Sampler: one already runs");
        return;
    }
    samplers.push_back(std::make_unique<ThreadSampler>(std::wstring(name.begin(), name.end()),
                                                       std::clamp(seconds, 1, 30)));
}

/// EDEN_NX2_STALL_SAMPLE=1: see common/nx2_core_idle.h.
class StallSampler {
public:
    StallSampler() {
        worker = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

private:
    static constexpr int Cores = 6;
    static constexpr int Window = 12; ///< ticks of ~0.5 ms

    void FindThreads() {
        const DWORD owner = GetCurrentProcessId();
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL found = Thread32First(snapshot, &entry); found;
             found = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != owner) {
                continue;
            }
            const HANDLE thread =
                OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SUSPEND_RESUME |
                               THREAD_GET_CONTEXT,
                           FALSE, entry.th32ThreadID);
            if (thread == nullptr) {
                continue;
            }
            PWSTR text{};
            GetThreadDescription(thread, &text);
            bool kept = false;
            for (int core = 0; text != nullptr && core < Cores; ++core) {
                if (std::wstring_view{text} == L"CPUCore_" + std::to_wstring(core) &&
                    threads[core] == nullptr) {
                    threads[core] = thread;
                    kept = true;
                }
            }
            if (text != nullptr) {
                LocalFree(text);
            }
            if (!kept) {
                CloseHandle(thread);
            }
        }
        CloseHandle(snapshot);
    }

    struct Sample {
        u64 rip;
        u64 lr;
        std::array<u64, 256> stack;
        std::array<u64, 24> frames; ///< Guest return addresses, innermost first (0: end)
    };

    /// The guest's call chain (x29 frame records) of the thread stopped now. The registers are the
    /// ones of its last block boundary; in host code, those it left compiled code with.
    void GuestFrames(int core, const CONTEXT& ctx, bool compiled, Sample& sample) {
        sample.frames.fill(0);
        if (compiled) {
            guest_state[core] = ctx.R15;
            guest_base[core] = ctx.R13;
        }
        if (guest_state[core] == 0) {
            return;
        }
        const HANDLE self = GetCurrentProcess();
        std::array<u64, 2> regs{}; // x29, x30
        SIZE_T done = 0;
        if (!ReadProcessMemory(self,
                               reinterpret_cast<const void*>(
                                   guest_state[core] + Common::JitGuestMap::StateFrameOffset),
                               &regs[0], sizeof(u64), &done) ||
            !ReadProcessMemory(self,
                               reinterpret_cast<const void*>(guest_state[core] +
                                                             Common::JitGuestMap::StateLinkOffset),
                               &regs[1], sizeof(u64), &done)) {
            return;
        }
        sample.frames[0] = regs[1];
        u64 frame = regs[0];
        for (size_t i = 1; i < sample.frames.size() && frame != 0 && (frame & 7) == 0; ++i) {
            std::array<u64, 2> record{};
            if (!ReadProcessMemory(self, reinterpret_cast<const void*>(guest_base[core] + frame),
                                   record.data(), sizeof(record), &done)) {
                break;
            }
            sample.frames[i] = record[1];
            if (record[0] <= frame) {
                break;
            }
            frame = record[0];
        }
    }

    bool Take(int core, Sample& sample) {
        const HANDLE thread = threads[core];
        if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
            return false;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        const bool got = GetThreadContext(thread, &ctx) != 0;
        if (got) {
            // No locks and no heap while the thread is stopped.
            sample.rip = ctx.Rip;
            std::memcpy(sample.stack.data(), reinterpret_cast<const void*>(ctx.Rsp),
                        sizeof(sample.stack));
            sample.lr = 0;
            MEMORY_BASIC_INFORMATION info{};
            // In compiled code r15 points at the guest registers.
            if (VirtualQuery(reinterpret_cast<LPCVOID>(ctx.R15), &info, sizeof(info)) != 0 &&
                info.State == MEM_COMMIT && (info.Protect & PAGE_READWRITE) != 0) {
                std::memcpy(&sample.lr,
                            reinterpret_cast<const u8*>(ctx.R15) +
                                Common::JitGuestMap::StateLinkOffset,
                            8);
            }
            // Compiled guest code is private memory. No module lookups here: they take the loader
            // lock, which the stopped thread may hold.
            MEMORY_BASIC_INFORMATION code{};
            const bool compiled =
                VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rip), &code, sizeof(code)) != 0 &&
                code.Type != MEM_IMAGE && sample.lr != 0;
            GuestFrames(core, ctx, compiled, sample);
        }
        ResumeThread(thread);
        return got;
    }

    std::string Describe(const Sample& sample) const {
        const auto in_exe = [this](u64 address) {
            return address >= base && address < base + 0x10000000;
        };
        const u64 rip = sample.rip;
        if (!in_exe(rip)) {
            HMODULE module{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(rip), &module)) {
                const auto [start, pc] = Common::JitGuestMap::LookupWithStart(rip);
                return fmt::format("guest {:#x} lr {:#x}", pc, sample.lr);
            }
        }
        std::string text;
        if (in_exe(rip)) {
            text = fmt::format("host {:x}", rip - base);
        } else {
            HMODULE module{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(rip), &module);
            text = "dll " + NearestExport(module, rip);
        }
        int callers = 0;
        for (const u64 word : sample.stack) {
            if (word >= base + 0x1000 && word < code_end && callers < 5) {
                text += fmt::format("<{:x}", word - base);
                ++callers;
            }
        }
        return text;
    }

    void Run(std::stop_token stop) {
        SetThreadDescription(GetCurrentThread(), L"Nx2StallSampler");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        code_end = base + nt->OptionalHeader.BaseOfCode + nt->OptionalHeader.SizeOfCode;
        const HANDLE timer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        std::array<std::array<bool, Window>, Cores> history{};
        std::unordered_map<std::string, u64> counts;
        u64 tick = 0, samples = 0, stalls = 0, stall_ticks = 0;
        bool in_stall = false;
        auto last = std::chrono::steady_clock::now();
        auto stall_begin = last;
        std::map<std::string, u64> stall_counts;
        std::map<u64, u64> stall_frames, total_frames;
        u64 stall_samples = 0, total_samples = 0;
        int stall_core = 0;
        ULONG64 stall_cycles = 0;
        u64 stall_tsc = 0;
        std::string last_chain;
        while (!stop.stop_requested()) {
            LARGE_INTEGER due{};
            due.QuadPart = -5000; // 0.5 ms
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 10);
            if (std::ranges::any_of(threads, [](HANDLE h) { return h == nullptr; })) {
                Sleep(500);
                FindThreads();
                continue;
            }
            const size_t slot = tick++ % Window;
            int waiting = 0;
            int worker_core = -1;
            for (int core = 0; core < Cores; ++core) {
                history[core][slot] =
                    Common::Nx2CoreIdle::g_idle[core].load(std::memory_order_relaxed);
                const auto idle = std::ranges::count(history[core], true);
                if (idle >= Window * 3 / 4) {
                    ++waiting;
                } else if (idle <= 1) {
                    worker_core = worker_core == -1 ? core : -2;
                }
            }
            const bool stall = waiting >= Cores - 2 && worker_core >= 0;
            const auto now = std::chrono::steady_clock::now();
            if (stall) {
                if (!in_stall) {
                    in_stall = true;
                    stall_begin = now;
                    stall_counts.clear();
                    stall_frames.clear();
                    stall_samples = 0;
                    stall_core = worker_core;
                    QueryThreadCycleTime(threads[worker_core], &stall_cycles);
                    stall_tsc = __rdtsc();
                }
                ++stall_ticks;
                static Sample sample;
                if (Take(worker_core, sample)) {
                    ++samples;
                    const std::string what = Describe(sample);
                    ++counts[what];
                    ++stall_counts[fmt::format("c{} {}", worker_core, what)];
                    std::set<u64> seen;
                    for (const u64 address : sample.frames) {
                        if (address != 0 && seen.insert(address).second) {
                            ++stall_frames[address];
                        }
                    }
                    ++stall_samples;
                    std::string chain;
                    for (const u64 address : sample.frames) {
                        if (address != 0) {
                            chain += fmt::format(" {:x}", address);
                        }
                    }
                    last_chain = std::move(chain);
                }
            } else if (in_stall) {
                in_stall = false;
                const double ms =
                    std::chrono::duration<double, std::milli>(now - stall_begin).count() + 5.0;
                if (ms >= 10.0) {
                    ++stalls;
                    LOG_INFO(Common, "Stall: one core worked alone for ~{:.0f} ms:{}", ms,
                             Top(stall_counts, 8));
                    std::vector<std::pair<u64, u64>> rows;
                    for (const auto& [address, count] : stall_frames) {
                        rows.emplace_back(count, address);
                        total_frames[address] += count;
                    }
                    total_samples += stall_samples;
                    std::ranges::sort(rows, std::greater{});
                    std::string line;
                    for (size_t i = 0; i < rows.size() && i < 16; ++i) {
                        line += fmt::format(" {:x}:{}", rows[i].second, rows[i].first);
                    }
                    // How much of the stall the thread really ran for: well under 100% means that
                    // it waited in the kernel or for a turn on its processor.
                    ULONG64 cycles = 0;
                    QueryThreadCycleTime(threads[stall_core], &cycles);
                    const double ran = 100.0 * static_cast<double>(cycles - stall_cycles) /
                                       static_cast<double>(__rdtsc() - stall_tsc + 1);
                    LOG_INFO(Common, "Stall guest frames ({} samples):{} | core {} ran {:.0f}% of it | "
                                     "last chain:{}",
                             stall_samples, line, stall_core, ran, last_chain);
                }
            }
            if (now - last > std::chrono::seconds(10)) {
                last = now;
                if (samples != 0) {
                    LOG_INFO(Common, "Stalls (10 s): {} over 10 ms, {} samples:{}", stalls, samples,
                             Top(counts, 40));
                }
                if (total_samples > 200) {
                    std::vector<std::pair<u64, u64>> rows;
                    for (const auto& [address, count] : total_frames) {
                        rows.emplace_back(count, address);
                    }
                    std::ranges::sort(rows, std::greater{});
                    std::string line;
                    for (size_t i = 0; i < rows.size() && i < 60; ++i) {
                        line += fmt::format(" {:x}:{}", rows[i].second, rows[i].first);
                    }
                    LOG_INFO(Common, "Stall frames total ({} samples):{}", total_samples, line);
                }
                counts.clear();
                samples = stalls = stall_ticks = 0;
            }
        }
    }

    template <typename Map>
    static std::string Top(const Map& map, size_t n) {
        std::vector<std::pair<u64, std::string>> rows;
        for (const auto& [text, count] : map) {
            rows.emplace_back(count, text);
        }
        std::ranges::sort(rows, std::greater{});
        std::string line;
        for (size_t i = 0; i < rows.size() && i < n; ++i) {
            line += fmt::format(" [{} {}]", rows[i].first, rows[i].second);
        }
        return line;
    }

    std::array<HANDLE, Cores> threads{};
    std::array<u64, Cores> guest_state{};
    std::array<u64, Cores> guest_base{};
    u64 base{};
    u64 code_end{};
    std::jthread worker;
};

/// EDEN_NX2_STALL_SAMPLE=2: the same stalls watched without ever stopping a thread (suspending the
/// emulated core made the stalls longer, see v270-v271): Windows' own thread states every ~2 ms.
class StallWatcher {
public:
    StallWatcher() {
        worker = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

private:
    static constexpr int Cores = 6;
    static constexpr u32 Running = 2, Waiting = 5;

    struct ThreadInfo { // SYSTEM_THREAD_INFORMATION
        LARGE_INTEGER kernel_time, user_time, create_time;
        ULONG wait_time;
        PVOID start_address;
        HANDLE process, thread;
        LONG priority, base_priority;
        ULONG context_switches, state, wait_reason;
    };
    struct ProcessInfo { // SYSTEM_PROCESS_INFORMATION
        ULONG next, thread_count;
        BYTE reserved1[48];
        USHORT name_length, name_max;
        PWSTR name;
        LONG base_priority;
        HANDLE id;
        PVOID reserved2;
        ULONG handle_count, session;
        PVOID reserved3[13];
        LARGE_INTEGER io[6];
    };

    static_assert(sizeof(ThreadInfo) == 80 && sizeof(ProcessInfo) == 256);

    static std::string Narrow(std::wstring_view text) {
        std::string out;
        for (const wchar_t c : text) {
            out += static_cast<char>(c);
        }
        return out;
    }

    const std::string& Name(DWORD id) {
        auto [it, added] = names.try_emplace(id);
        if (added) {
            it->second = fmt::format("tid{}", id);
            if (const HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id)) {
                PWSTR text{};
                if (SUCCEEDED(GetThreadDescription(t, &text)) && text != nullptr) {
                    if (text[0] != 0) {
                        it->second = Narrow(text);
                    }
                    LocalFree(text);
                }
                CloseHandle(t);
            }
        }
        return it->second;
    }

    struct Seen {
        std::map<std::string, u32> core_state;
        std::map<std::string, u32> running;
        u32 snapshots{};
        double query_us{};
        std::map<u64, u32> inclusive;
        std::map<std::string, u32> leaves;
        u32 chains{};
    };

    /// Every 20 ms: which of our time-critical threads are ready to run but have no processor.
    void CountStarved() {
        using Query = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);
        static const Query query = reinterpret_cast<Query>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
        ULONG needed = 0;
        if (query == nullptr ||
            query(5, buffer.data(), static_cast<ULONG>(buffer.size()), &needed) != 0) {
            buffer.resize(needed + 256 * 1024);
            return;
        }
        ++starved_snapshots;
        const DWORD self = GetCurrentProcessId();
        std::vector<std::string> busy;
        bool front_ready = false;
        for (const u8* at = buffer.data();;) {
            const auto* process = reinterpret_cast<const ProcessInfo*>(at);
            const auto* threads = reinterpret_cast<const ThreadInfo*>(process + 1);
            const DWORD pid = static_cast<DWORD>(reinterpret_cast<uintptr_t>(process->id));
            for (ULONG i = 0; pid != 0 && i < process->thread_count; ++i) {
                const ULONG state = threads[i].state;
                const DWORD id = static_cast<DWORD>(reinterpret_cast<uintptr_t>(threads[i].thread));
                if (state == Running && threads[i].priority >= 8) {
                    busy.push_back(pid == self
                                       ? fmt::format("{}/{}", Name(id), threads[i].priority)
                                       : fmt::format("{}:{}/{}",
                                                     process->name != nullptr
                                                         ? Narrow({process->name,
                                                                   process->name_length /
                                                                       sizeof(wchar_t)})
                                                         : "System",
                                                     id, threads[i].priority));
                }
                // Ready, standby and deferred ready.
                if (pid != self || (state != 1 && state != 3 && state != 7)) {
                    continue;
                }
                const std::string& name = Name(id);
                if (name.starts_with("CPUCore_") || name.starts_with("GPU") ||
                    name.starts_with("Vulkan") || name == "HostTiming") {
                    ++starved[name];
                    if (name == "GPU") {
                        front_ready = true;
                        ++front_states[fmt::format("state{}/{}", state, threads[i].priority)];
                    }
                }
            }
            if (process->next == 0) {
                break;
            }
            at += process->next;
        }
        for (const std::string& name : busy) {
            ++(front_ready ? beside_front : beside_other)[name];
        }
    }

    void Snapshot(int core, Seen& seen) {
        using Query = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);
        static const Query query = reinterpret_cast<Query>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                   "NtQuerySystemInformation")));
        const auto begin = std::chrono::steady_clock::now();
        ULONG needed = 0;
        if (query == nullptr ||
            query(5, buffer.data(), static_cast<ULONG>(buffer.size()), &needed) != 0) {
            buffer.resize(needed + 256 * 1024);
            return;
        }
        ++seen.snapshots;
        seen.query_us +=
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin)
                .count();
        const DWORD self = GetCurrentProcessId();
        for (const u8* at = buffer.data();;) {
            const auto* process = reinterpret_cast<const ProcessInfo*>(at);
            const auto* threads = reinterpret_cast<const ThreadInfo*>(process + 1);
            const DWORD pid = static_cast<DWORD>(reinterpret_cast<uintptr_t>(process->id));
            for (ULONG i = 0; pid != 0 && i < process->thread_count; ++i) {
                const ThreadInfo& thread = threads[i];
                const DWORD id = static_cast<DWORD>(reinterpret_cast<uintptr_t>(thread.thread));
                if (pid == self) {
                    const std::string& name = Name(id);
                    if (name == cores[core]) {
                        if (handles[core] == nullptr) {
                            handles[core] = OpenThread(
                                THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                    THREAD_QUERY_LIMITED_INFORMATION,
                                FALSE, id);
                        }
                        ++seen.core_state[thread.state == Waiting
                                              ? fmt::format("wait{}", thread.wait_reason)
                                              : fmt::format("state{}", thread.state)];
                    }
                    if (thread.state == Running) {
                        ++seen.running[fmt::format("{}/{}", name, thread.priority)];
                    }
                } else if (thread.state == Running) {
                    ++seen.running[fmt::format(
                        "{}:{}/{}",
                        process->name != nullptr
                            ? Narrow({process->name, process->name_length / sizeof(wchar_t)})
                            : "System",
                        id, thread.priority)];
                }
            }
            if (process->next == 0) {
                break;
            }
            at += process->next;
        }
    }

    /// Finds where an emulated core's guest registers and guest memory are: the only time its
    /// thread is stopped, once.
    void Locate(int core) {
        if (guest_state[core] != 0 || handles[core] == nullptr) {
            return;
        }
        if (SuspendThread(handles[core]) == static_cast<DWORD>(-1)) {
            return;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        MEMORY_BASIC_INFORMATION code{}, state{};
        const bool compiled =
            GetThreadContext(handles[core], &ctx) != 0 &&
            VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rip), &code, sizeof(code)) != 0 &&
            code.Type != MEM_IMAGE && code.State == MEM_COMMIT &&
            VirtualQuery(reinterpret_cast<LPCVOID>(ctx.R15), &state, sizeof(state)) != 0 &&
            state.State == MEM_COMMIT && (state.Protect & PAGE_READWRITE) != 0;
        ResumeThread(handles[core]);
        if (compiled) {
            guest_state[core] = ctx.R15;
            guest_base[core] = ctx.R13;
        }
    }

    /// The guest call chain now, read while the thread runs (a torn read only spoils one sample).
    void Chain(int core, std::map<u64, u32>& inclusive, std::map<std::string, u32>& leaves) {
        if (guest_state[core] == 0) {
            return;
        }
        const HANDLE self = GetCurrentProcess();
        std::array<u64, 2> regs{};
        SIZE_T done = 0;
        if (!ReadProcessMemory(self,
                               reinterpret_cast<const void*>(
                                   guest_state[core] + Common::JitGuestMap::StateFrameOffset),
                               &regs[0], sizeof(u64), &done) ||
            !ReadProcessMemory(self,
                               reinterpret_cast<const void*>(guest_state[core] +
                                                             Common::JitGuestMap::StateLinkOffset),
                               &regs[1], sizeof(u64), &done)) {
            return;
        }
        std::set<u64> seen{regs[1]};
        std::string leaf = fmt::format("{:x}", regs[1]);
        u64 frame = regs[0];
        for (int i = 0; i < 24 && frame != 0 && (frame & 7) == 0; ++i) {
            std::array<u64, 2> record{};
            if (!ReadProcessMemory(self, reinterpret_cast<const void*>(guest_base[core] + frame),
                                   record.data(), sizeof(record), &done)) {
                break;
            }
            seen.insert(record[1]);
            if (i < 3) {
                leaf += fmt::format("<{:x}", record[1]);
            }
            if (record[0] <= frame) {
                break;
            }
            frame = record[0];
        }
        for (const u64 address : seen) {
            ++inclusive[address];
        }
        ++leaves[leaf];
    }

    static std::string Addresses(const std::map<u64, u32>& map, size_t n) {
        std::vector<std::pair<u32, u64>> rows;
        for (const auto& [address, count] : map) {
            rows.emplace_back(count, address);
        }
        std::ranges::sort(rows, std::greater{});
        std::string line;
        for (size_t i = 0; i < rows.size() && i < n; ++i) {
            line += fmt::format(" {:x}x{}", rows[i].second, rows[i].first);
        }
        return line;
    }

    template <typename Map>
    static std::string Text(const Map& map, size_t n) {
        std::vector<std::pair<u32, std::string>> rows;
        for (const auto& [text, count] : map) {
            rows.emplace_back(count, text);
        }
        std::ranges::sort(rows, std::greater{});
        std::string line;
        for (size_t i = 0; i < rows.size() && i < n; ++i) {
            line += fmt::format(" {}x{}", rows[i].second, rows[i].first);
        }
        return line;
    }

    void Run(std::stop_token stop) {
        SetThreadDescription(GetCurrentThread(), L"Nx2StallWatcher");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        for (int core = 0; core < Cores; ++core) {
            cores[core] = "CPUCore_" + std::to_string(core);
        }
        const HANDLE timer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        using Clock = std::chrono::steady_clock;
        std::array<Clock::time_point, Cores> idle_since{}, busy_since{};
        std::array<bool, Cores> was_idle{};
        for (int core = 0; core < Cores; ++core) {
            idle_since[core] = busy_since[core] = Clock::now();
        }
        int alone = -1;
        Clock::time_point begin{};
        Seen seen;
        std::map<std::string, u32> total, all_leaves;
        std::map<u64, u32> all_frames;
        u64 all_chains = 0;
        auto last_report = Clock::now();
        auto last_starved = last_report;
        while (!stop.stop_requested()) {
            LARGE_INTEGER due{};
            due.QuadPart = alone >= 0 ? -5000 : -10000;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 20);
            const auto now = Clock::now();
            int waiting = 0;
            int busy = -1;
            for (int core = 0; core < Cores; ++core) {
                const bool idle =
                    Common::Nx2CoreIdle::g_idle[core].load(std::memory_order_relaxed);
                if (idle != was_idle[core]) {
                    was_idle[core] = idle;
                    (idle ? idle_since : busy_since)[core] = now;
                }
                if (idle && now - idle_since[core] > std::chrono::milliseconds(4)) {
                    ++waiting;
                } else if (!idle && now - busy_since[core] > std::chrono::milliseconds(6)) {
                    busy = core;
                }
            }
            if (waiting >= Cores - 2 && busy >= 0 && (alone < 0 || alone == busy)) {
                if (alone < 0) {
                    alone = busy;
                    begin = busy_since[busy];
                    seen = {};
                }
                Locate(busy);
                Chain(busy, seen.inclusive, seen.leaves);
                ++seen.chains;
                if (seen.chains % 8 == 1) {
                    Snapshot(busy, seen);
                }
            } else if (alone >= 0) {
                const double ms = std::chrono::duration<double, std::milli>(now - begin).count();
                if (ms >= 14.0 && seen.snapshots != 0) {
                    LOG_INFO(Common,
                             "Alone: core {} for {:.0f} ms, {} snapshots ({:.0f} us each): its "
                             "thread{} | running:{}",
                             alone, ms, seen.snapshots, seen.query_us / seen.snapshots,
                             Text(seen.core_state, 8), Text(seen.running, 22));
                    for (const auto& [text, count] : seen.core_state) {
                        total[text] += count;
                    }
                    LOG_INFO(Common, "Alone frames ({} samples):{} | leaves:{}", seen.chains,
                             Addresses(seen.inclusive, 18), Text(seen.leaves, 7));
                    for (const auto& [address, count] : seen.inclusive) {
                        all_frames[address] += count;
                    }
                    for (const auto& [leaf, count] : seen.leaves) {
                        all_leaves[leaf] += count;
                    }
                    all_chains += seen.chains;
                }
                alone = -1;
            }
            if (now - last_starved > std::chrono::milliseconds(20)) {
                last_starved = now;
                CountStarved();
                if (starved_snapshots >= 500) {
                    LOG_INFO(Common, "Ready without a processor ({} snapshots):{}",
                             starved_snapshots, Text(starved, 16));
                    LOG_INFO(Common, "Front ready:{} | running then:{} | running otherwise:{}",
                             Text(front_states, 6), Text(beside_front, 24),
                             Text(beside_other, 24));
                    front_states.clear();
                    beside_front.clear();
                    beside_other.clear();
                    starved.clear();
                    starved_snapshots = 0;
                }
            }
            if (now - last_report > std::chrono::seconds(30)) {
                last_report = now;
                LOG_INFO(Common, "Alone total:{}", Text(total, 12));
                LOG_INFO(Common, "Alone frames total ({} samples):{} | leaves:{}", all_chains,
                         Addresses(all_frames, 60), Text(all_leaves, 40));
            }
        }
    }

    std::map<std::string, u32> starved, front_states, beside_front, beside_other;
    u32 starved_snapshots{};
    std::array<std::string, Cores> cores;
    std::array<HANDLE, Cores> handles{};
    std::array<u64, Cores> guest_state{}, guest_base{};
    std::unordered_map<DWORD, std::string> names;
    std::vector<u8> buffer = std::vector<u8>(2 * 1024 * 1024);
    std::jthread worker;
};

void StartNx2CpuLayout() {
    if (Common::Nx2CoreIdle::Enabled()) {
        const char* mode = std::getenv("EDEN_NX2_STALL_SAMPLE");
        if (mode != nullptr && mode[0] == '2') {
            static StallWatcher stall_watcher;
        } else {
            static StallSampler stall_sampler;
        }
    }
    // v123: this runs once per started thread; the samplers were created again each time (seven
    // samplers suspended GPUBack at once, a hitch every 10 s and a crash).
    static std::atomic<bool> samplers_started{false};
    if (const char* name = std::getenv("EDEN_NX2_SAMPLE");
        name != nullptr && name[0] != '\0' && !samplers_started.exchange(true)) {
        // A comma-separated list samples several threads (one sampler each).
        static std::vector<std::unique_ptr<ThreadSampler>> samplers;
        std::string_view list{name};
        while (!list.empty()) {
            const size_t comma = list.find(',');
            const std::string_view one = list.substr(0, comma);
            if (!one.empty()) {
                samplers.push_back(
                    std::make_unique<ThreadSampler>(std::wstring(one.begin(), one.end())));
            }
            if (comma == std::string_view::npos) {
                break;
            }
            list.remove_prefix(comma + 1);
        }
    }
    if (const char* mode = std::getenv("EDEN_NX2_CPU_LAYOUT"); mode != nullptr && mode[0] != '0') {
        static HybridLayoutPolicy hybrid{mode};
        return;
    }
    static CpuLayoutPolicy policy;
}

std::string CaptureOwnStack() {
    void* frames[24]{};
    const USHORT count = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::string text;
    for (USHORT i = 0; i < count; ++i) {
        const auto address = reinterpret_cast<uintptr_t>(frames[i]);
        text += fmt::format(" {:x}", address >= base ? address - base : address);
    }
    return text;
}

void LogThreadStack(unsigned long thread_id, const char* why) {
    const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                         THREAD_QUERY_INFORMATION,
                                     FALSE, thread_id);
    if (thread == nullptr) {
        return;
    }
    const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    std::array<u64, 24> frames{};
    size_t count = 0;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(thread, &ctx)) {
            // Only within the stack's own memory: a thread stopped in game code has none of ours
            // above it, and reading where that led crashed.
            MEMORY_BASIC_INFORMATION stack{};
            const bool known =
                VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rsp), &stack, sizeof(stack)) != 0 &&
                stack.State == MEM_COMMIT;
            const u64 stack_begin = known ? ctx.Rsp : 0;
            const u64 stack_end =
                known ? reinterpret_cast<u64>(stack.BaseAddress) + stack.RegionSize : 0;
            constexpr u64 Margin = 4096; // What one frame may read above its stack pointer
            for (; count < frames.size(); ++count) {
                if (ctx.Rsp < stack_begin || ctx.Rsp + Margin > stack_end || ctx.Rsp % 8 != 0) {
                    break;
                }
                frames[count] = ctx.Rip;
                DWORD64 image{};
                auto* function =
                    const_cast<PRUNTIME_FUNCTION>(RtlLookupFunctionEntry(ctx.Rip, &image, nullptr));
                if (function == nullptr) {
                    if (ctx.Rsp == 0) {
                        break;
                    }
                    ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                    ctx.Rsp += 8;
                } else {
                    PVOID handler_data{};
                    DWORD64 establisher{};
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, function, &ctx,
                                     &handler_data, &establisher, nullptr);
                }
                if (ctx.Rip == 0) {
                    ++count;
                    break;
                }
            }
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    std::string text;
    for (size_t i = 0; i < count; ++i) {
        const u64 address = frames[i];
        if (address >= base && address < base + 0x10000000) {
            text += fmt::format(" {:x}", address - base);
        } else {
            HMODULE module{};
            std::string name = "?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(address), &module)) {
                wchar_t path[MAX_PATH]{};
                const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
                std::wstring wide(path, length);
                const size_t slash = wide.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    wide = wide.substr(slash + 1);
                }
                name.assign(wide.begin(), wide.end());
            }
            text += fmt::format(" [{}]", name);
        }
    }
    LOG_WARNING(Common, "Stack ({}):{}", why, text);
}

void LogOtherThreadStacks(const char* why) {
    // v125: the thread snapshot and the name lookups took ~45 ms, so the stacks showed what the
    // threads did 45 ms after the stall. The wanted threads are listed once, then reused.
    static std::vector<std::pair<DWORD, std::string>> threads;
    // Another game has other threads, and Windows gives their numbers again.
    if (std::ranges::any_of(threads, [](const auto& each) {
            const HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, each.first);
            const bool ours = t != nullptr && GetProcessIdOfThread(t) == GetCurrentProcessId();
            if (t != nullptr) {
                CloseHandle(t);
            }
            return !ours;
        })) {
        threads.clear();
    }
    if (threads.empty()) {
        const DWORD owner = GetCurrentProcessId();
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL found = Thread32First(snapshot, &entry); found;
             found = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != owner) {
                continue;
            }
            const HANDLE t =
                OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
            if (t == nullptr) {
                continue;
            }
            PWSTR text{};
            GetThreadDescription(t, &text);
            std::wstring name = text != nullptr ? std::wstring{text} : std::wstring{};
            if (text != nullptr) {
                LocalFree(text);
            }
            CloseHandle(t);
            const bool wanted = name == L"GPUFencingThread" || name == L"VulkanWorker" ||
                                name == L"GPUBack" || name == L"VulkanPresent" ||
                                name == L"GPU" || name.rfind(L"CPUCore_", 0) == 0 ||
                                name == L"VkPipelineSerialization" || name == L"FS" ||
                                name == L"GPURender";
            if (wanted) {
                threads.emplace_back(entry.th32ThreadID, std::string(name.begin(), name.end()));
            }
        }
        CloseHandle(snapshot);
        // GPU and the cores first: they are what a stall is about.
        std::stable_sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) {
            const auto rank = [](const std::string& n) {
                return n == "GPU" ? 0 : n == "GPUBack" ? 1 : n.rfind("CPUCore_", 0) == 0 ? 2 : 3;
            };
            return rank(a.second) < rank(b.second);
        });
    }
    for (const auto& [id, name] : threads) {
        const std::string label = fmt::format("{} {}", name, why);
        LogThreadStack(id, label.c_str());
    }
}

} // namespace Common::Windows

#include "common/spin_recursive_mutex.h"

namespace Common::SpinWait {
namespace {
using WaitFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
using WakeFn = VOID(WINAPI*)(PVOID);
struct SynchFns {
    WaitFn wait{};
    WakeFn wake{};
};
const SynchFns& Synch() {
    static const SynchFns fns = [] {
        SynchFns result{};
        HMODULE module = GetModuleHandleW(L"kernelbase.dll");
        if (module == nullptr) {
            module = LoadLibraryW(L"api-ms-win-core-synch-l1-2-0.dll");
        }
        if (module != nullptr) {
            result.wait = reinterpret_cast<WaitFn>(
                reinterpret_cast<void*>(GetProcAddress(module, "WaitOnAddress")));
            result.wake = reinterpret_cast<WakeFn>(
                reinterpret_cast<void*>(GetProcAddress(module, "WakeByAddressSingle")));
        }
        return result;
    }();
    return fns;
}
} // namespace

void WaitBounded(void* address, std::uint32_t held) {
    const SynchFns& fns = Synch();
    if (fns.wait != nullptr) {
        fns.wait(address, &held, sizeof(held), 1);
        return;
    }
    Sleep(0);
}

bool LockStats() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_LOCK_STATS");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

void NoteLockWait(std::uint32_t owner, std::uint64_t cycles) {
    static std::mutex guard;
    static std::map<std::pair<DWORD, DWORD>, std::pair<u64, u64>> waits; // (waiter, owner)
    static auto window = std::chrono::steady_clock::now();
    static u64 window_tsc = __rdtsc();
    std::scoped_lock lk{guard};
    auto& entry = waits[{GetCurrentThreadId(), owner}];
    ++entry.first;
    entry.second += cycles;
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(10)) {
        return;
    }
    const auto name = [](DWORD tid) {
        std::string text = std::to_string(tid);
        if (const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid)) {
            PWSTR wide{};
            if (SUCCEEDED(GetThreadDescription(thread, &wide)) && wide != nullptr) {
                if (wide[0] != 0) {
                    text = Common::UTF16ToUTF8(wide);
                }
                LocalFree(wide);
            }
            CloseHandle(thread);
        }
        return text;
    };
    const u64 tsc = __rdtsc();
    std::vector<std::pair<std::pair<DWORD, DWORD>, std::pair<u64, u64>>> sorted(waits.begin(),
                                                                                waits.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) {
        return a.second.second > b.second.second;
    });
    std::string line;
    for (size_t i = 0; i < sorted.size() && i < 10; ++i) {
        line += fmt::format(" {} for {}: {} waits {:.2f}%;", name(sorted[i].first.first),
                            name(sorted[i].first.second), sorted[i].second.first,
                            100.0 * static_cast<double>(sorted[i].second.second) /
                                static_cast<double>(tsc - window_tsc));
    }
    LOG_INFO(Common, "Lock waits (10 s, share of the time):{}", line);
    waits.clear();
    window = now;
    window_tsc = tsc;
}

bool LongWaitReports() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_LOCK_DUMP");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

void ReportLongWait(std::uint32_t owner, std::uint32_t waited_ms) {
    // Not during boot and loading, which used all the reports up before play.
    static const auto started = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - started < std::chrono::seconds(90)) {
        return;
    }
    static std::atomic<int> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) >= 60) {
        return;
    }
    char why[96];
    std::snprintf(why, sizeof(why), "lock owner, thread %lu waited %u ms",
                  static_cast<unsigned long>(GetCurrentThreadId()), waited_ms);
    Common::Windows::LogThreadStack(owner, why);
}

void FlushOthers() {
    FlushProcessWriteBuffers();
}

void WakeOne(void* address) {
    const SynchFns& fns = Synch();
    if (fns.wake != nullptr) {
        fns.wake(address);
    }
}
} // namespace Common::SpinWait
