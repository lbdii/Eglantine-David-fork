// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <fmt/format.h>
#include "common/logging.h"
#include "common/nx2_alloc_stats.h"

extern "C" char __ImageBase;

namespace Common::Nx2Alloc {
struct Slot {
    std::uintptr_t caller;
    std::uint64_t count;
    std::uint64_t bytes;
};
namespace {
constexpr std::size_t TableSize = 4096;
struct State {
    std::array<Slot, TableSize> table{};
    std::uint64_t total{}, total_bytes{};
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    const char* name{};
    bool logging{};
};
thread_local State* t_state = nullptr;
std::uintptr_t g_base = 0;
} // namespace

/// Apart from the allocators: its table on the stack made each allocation of the whole process touch
/// 24 pages of stack first, with the statistics off (v410).
[[gnu::noinline, gnu::cold]] void NoteSlow(std::uintptr_t caller, std::size_t size) {
    State* const s = t_state;
    if (s == nullptr || s->logging) [[likely]] {
        return;
    }
    ++s->total;
    s->total_bytes += size;
    std::size_t i = (caller >> 2) % TableSize;
    for (std::size_t probe = 0; probe < 16; ++probe, i = (i + 1) % TableSize) {
        if (s->table[i].caller == caller || s->table[i].caller == 0) {
            s->table[i].caller = caller;
            ++s->table[i].count;
            s->table[i].bytes += size;
            break;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - s->last < std::chrono::seconds{10}) {
        return;
    }
    s->last = now;
    s->logging = true;
    std::array<Slot, TableSize> sorted = s->table;
    std::sort(sorted.begin(), sorted.end(),
              [](const Slot& a, const Slot& b) { return a.count > b.count; });
    std::string text;
    for (std::size_t k = 0; k < 30 && sorted[k].count != 0; ++k) {
        text += fmt::format(" {:x}:{}/{}KiB", sorted[k].caller - g_base, sorted[k].count,
                            sorted[k].bytes / 1024);
    }
    LOG_INFO(Common, "Allocations on {} (10 s): {} ({} KiB), by caller (exe offset):{}", s->name,
             s->total, s->total_bytes / 1024, text);
    s->table = {};
    s->total = s->total_bytes = 0;
    s->logging = false;
}

void TrackThisThread(const char* name) {
    static const bool enabled = std::getenv("EDEN_NX2_ALLOC_STATS") != nullptr;
    if (!enabled) {
        return;
    }
    if (g_base == 0) {
        g_base = reinterpret_cast<std::uintptr_t>(&__ImageBase);
    }
    auto* state = static_cast<State*>(std::malloc(sizeof(State)));
    new (state) State{};
    state->name = name;
    t_state = state;
}
} // namespace Common::Nx2Alloc

#define NX2_NOTE(size) \
    if (Common::Nx2Alloc::t_state != nullptr) [[unlikely]] \
    Common::Nx2Alloc::NoteSlow(reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), size)

namespace Common::Nx2Alloc {
void NoteSlow(std::uintptr_t caller, std::size_t size);
}

#ifdef _WIN32
#include <cstring>
#include <mimalloc.h>
#include "common/nx2_heap.h"
#include "common/nx2_large_pages.h"

namespace Common::Nx2Heap {
namespace {
bool g_on = false; ///< Set once, by the main thread before it starts others
using FreeFunction = void(__cdecl*)(void*);
FreeFunction g_runtime_free = nullptr;

inline void* Take(std::size_t size) {
    return g_on ? mi_malloc(size) : std::malloc(size ? size : 1);
}

void __cdecl Give(void* p) {
    if (mi_is_in_heap_region(p)) [[likely]] {
        mi_free(p);
    } else {
        g_runtime_free(p);
    }
}

inline void Return(void* p) {
    if (g_on) [[likely]] {
        Give(p);
    } else {
        std::free(p);
    }
}

/// Replaces `free` in the import table of a loaded module: libstdc++'s operator delete, which Qt
/// uses too, gets objects that this program made, and std::string moves its text between both.
FreeFunction* FindFree(HMODULE module) {
    if (module == nullptr) {
        return nullptr;
    }
    auto* const base = reinterpret_cast<u8*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0) {
        return nullptr;
    }
    for (auto* import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
             base + directory.VirtualAddress);
         import->Name != 0; ++import) {
        if (import->OriginalFirstThunk == 0) {
            continue;
        }
        const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + import->OriginalFirstThunk);
        auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + import->FirstThunk);
        for (; name->u1.AddressOfData != 0; ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) {
                continue;
            }
            const auto* const by_name =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), "free") == 0) {
                return reinterpret_cast<FreeFunction*>(&slot->u1.Function);
            }
        }
    }
    return nullptr;
}

bool Replace(FreeFunction* slot) {
    DWORD before{};
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &before)) {
        return false;
    }
    *slot = &Give;
    VirtualProtect(slot, sizeof(*slot), before, &before);
    return true;
}

/// The heap's first memory, in large pages.
void AddLargePages() {
    constexpr std::size_t Alignment = std::size_t{32} << 20;
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!LargePages::Allowed() || !GlobalMemoryStatusEx(&memory) ||
        memory.ullTotalPhys < (u64{24} << 30)) {
        return;
    }
    for (std::size_t size = std::size_t{256} << 20; size >= std::size_t{64} << 20; size /= 2) {
        void* const room = VirtualAlloc(nullptr, size + Alignment, MEM_RESERVE, PAGE_NOACCESS);
        if (room == nullptr) {
            return;
        }
        VirtualFree(room, 0, MEM_RELEASE);
        void* const at = reinterpret_cast<void*>(
            (reinterpret_cast<std::uintptr_t>(room) + Alignment - 1) & ~(Alignment - 1));
        if (void* const large = LargePages::Allocate(at, size, PAGE_READWRITE)) {
            mi_manage_os_memory(large, size, true, true, true, -1);
            return;
        }
    }
}
} // Anonymous namespace

void Start() {
    const char* const value = std::getenv("EDEN_NX2_HEAP");
    if (g_on || (value != nullptr && value[0] == '0')) {
        return;
    }
    FreeFunction* const library = FindFree(GetModuleHandleW(L"libstdc++-6.dll"));
    FreeFunction* const program = FindFree(GetModuleHandleW(nullptr));
    if (library == nullptr || program == nullptr) {
        return;
    }
    g_runtime_free = *library;
    // The program's own `free` as well: what new returned could always be given to it.
    if (!Replace(library) || !Replace(program)) {
        return; // (Give() still knows whose memory it gets.)
    }
    AddLargePages();
    g_on = true;
}
} // namespace Common::Nx2Heap
#else
#include "common/nx2_heap.h"
namespace Common::Nx2Heap {
void Start() {}
inline void* Take(std::size_t size) {
    return std::malloc(size ? size : 1);
}
inline void Return(void* p) {
    std::free(p);
}
} // namespace Common::Nx2Heap
#endif

void* operator new(std::size_t size) {
    NX2_NOTE(size);
    if (void* p = Common::Nx2Heap::Take(size)) {
        return p;
    }
    std::abort();
}
void* operator new[](std::size_t size) {
    NX2_NOTE(size);
    if (void* p = Common::Nx2Heap::Take(size)) {
        return p;
    }
    std::abort();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    NX2_NOTE(size);
    return Common::Nx2Heap::Take(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    NX2_NOTE(size);
    return Common::Nx2Heap::Take(size);
}
void operator delete(void* p) noexcept { Common::Nx2Heap::Return(p); }
void operator delete[](void* p) noexcept { Common::Nx2Heap::Return(p); }
void operator delete(void* p, std::size_t) noexcept { Common::Nx2Heap::Return(p); }
void operator delete[](void* p, std::size_t) noexcept { Common::Nx2Heap::Return(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { Common::Nx2Heap::Return(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { Common::Nx2Heap::Return(p); }
