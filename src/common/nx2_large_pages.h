// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// v425: memory in pages of 2 MiB, where Windows lets this user have them ("Lock pages in memory",
// off by default; the "grandes pages" script beside the emulator asks for it once). A processor
// keeps the place of some 512 pages of code and 2048 of data at hand; one emulated core of Ocarina
// of Time runs code of 1800 pages of 4 KiB in a scene, which is a dozen of 2 MiB.
// EDEN_NX2_LARGE_PAGES=0: never.

#include <atomic>
#include <cstdlib>

#include "common/common_types.h"

#ifdef _WIN32
#include <windows.h>
#undef interface
#undef GetCurrentTime
#undef CreateEvent
#undef GetObject
#undef ERROR
#endif

namespace Common::LargePages {

constexpr size_t PageSize = size_t{2} << 20;

inline std::atomic<u64> g_bytes{0};   ///< Given in large pages
inline std::atomic<u64> g_refused{0}; ///< Asked for, and refused by Windows (no 2 MiB free)

#ifdef _WIN32
/// Whether this process may ask for them (its token's privilege, enabled here).
inline bool Allowed() {
    static const bool allowed = [] {
        if (const char* value = std::getenv("EDEN_NX2_LARGE_PAGES");
            value != nullptr && value[0] == '0') {
            return false;
        }
        if (GetLargePageMinimum() != PageSize) {
            return false;
        }
        HANDLE token{};
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
            return false;
        }
        TOKEN_PRIVILEGES privileges{};
        privileges.PrivilegeCount = 1;
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        const bool enabled =
            LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege",
                                  &privileges.Privileges[0].Luid) &&
            AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr) &&
            GetLastError() == ERROR_SUCCESS;
        CloseHandle(token);
        return enabled;
    }();
    return allowed;
}

/// `size` (a multiple of 2 MiB) of committed, zeroed memory, at `at` if it is not null; null when
/// refused. Freed with VirtualFree(p, 0, MEM_RELEASE).
inline void* Allocate(void* at, size_t size, DWORD protection) {
    if (!Allowed()) {
        return nullptr;
    }
    void* const memory =
        VirtualAlloc(at, size, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, protection);
    if (memory != nullptr) {
        g_bytes.fetch_add(size, std::memory_order_relaxed);
    } else {
        g_refused.fetch_add(size, std::memory_order_relaxed);
    }
    return memory;
}
#else
inline bool Allowed() {
    return false;
}
#endif

} // namespace Common::LargePages
