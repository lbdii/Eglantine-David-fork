// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>
#include <type_traits>

#include "common/common_types.h"

#ifdef _WIN32
#include <windows.h>
#undef interface
#undef GetCurrentTime
#undef CreateEvent
#undef GetObject
#undef ERROR
#endif

namespace Common {
/// v257: std::atomic::wait of this libstdc++ has no native wait on Windows: it sleeps on a
/// condition variable shared by every address of a hash bucket. These use WaitOnAddress, which
/// compares the value and sleeps atomically. EDEN_NX2_NATIVE_WAIT=0: std::atomic::wait.
class Nx2WaitAddress {
public:
    template <typename T>
    static void Wait(const std::atomic<T>& value, std::type_identity_t<T> seen) {
        static_assert(sizeof(std::atomic<T>) == sizeof(T));
#ifdef _WIN32
        if (const auto& api = Api(); api.wait != nullptr) {
            while (value.load(std::memory_order_seq_cst) == seen) {
                api.wait(const_cast<std::atomic<T>*>(&value), &seen, sizeof(seen), INFINITE);
            }
            return;
        }
#endif
        value.wait(seen, std::memory_order_seq_cst);
    }
    template <typename T>
    static void NotifyAll(std::atomic<T>& value) {
#ifdef _WIN32
        if (const auto& api = Api(); api.wake != nullptr) {
            api.wake(&value);
            return;
        }
#endif
        value.notify_all();
    }

private:
#ifdef _WIN32
    struct Functions {
        BOOL(WINAPI* wait)(volatile VOID*, PVOID, SIZE_T, DWORD) = nullptr;
        void(WINAPI* wake)(PVOID) = nullptr;
    };
    static const Functions& Api() {
        static const Functions functions = [] {
            Functions f;
            const char* text = std::getenv("EDEN_NX2_NATIVE_WAIT");
            if (text != nullptr && text[0] == '0') {
                return f;
            }
            const HMODULE module = GetModuleHandleW(L"KernelBase.dll");
            if (module == nullptr) {
                return f;
            }
            const auto wait = reinterpret_cast<decltype(f.wait)>(
                reinterpret_cast<void*>(GetProcAddress(module, "WaitOnAddress")));
            const auto wake = reinterpret_cast<decltype(f.wake)>(
                reinterpret_cast<void*>(GetProcAddress(module, "WakeByAddressAll")));
            if (wait != nullptr && wake != nullptr) {
                f.wait = wait;
                f.wake = wake;
            }
            return f;
        }();
        return functions;
    }
#endif
};
} // namespace Common
