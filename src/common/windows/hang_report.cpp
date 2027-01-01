// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
// (after windows.h)
#include <psapi.h>
#include <tlhelp32.h>

#include <fmt/format.h>

#include "common/logging.h"
#include "common/nx2_live.h"
#include "common/thread.h"
#include "common/windows/hang_report.h"

namespace Common::Windows {
namespace {

std::atomic<bool> frames_expected{false};
std::atomic<bool> end_expected{false};

struct Module {
    u64 begin;
    u64 end;
    std::string name;
};

struct Stopped {
    DWORD id{};
    std::string name;
    u64 cpu_ms{};
    u64 rip{};
    std::vector<u64> stack; ///< Copied while the thread was stopped, sized before
    size_t words{};
};

std::vector<Module> Modules() {
    std::array<HMODULE, 512> handles{};
    DWORD bytes = 0;
    std::vector<Module> modules;
    const HANDLE process = GetCurrentProcess();
    if (!K32EnumProcessModules(process, handles.data(), sizeof(handles), &bytes)) {
        return modules;
    }
    const size_t count = (std::min)(handles.size(), size_t{bytes / sizeof(HMODULE)});
    for (size_t i = 0; i < count; ++i) {
        MODULEINFO info{};
        char name[MAX_PATH]{};
        if (K32GetModuleInformation(process, handles[i], &info, sizeof(info))) {
            K32GetModuleBaseNameA(process, handles[i], name, MAX_PATH);
            const u64 begin = reinterpret_cast<u64>(info.lpBaseOfDll);
            modules.push_back({begin, begin + info.SizeOfImage, name});
        }
    }
    return modules;
}

u64 CpuTime(HANDLE thread) {
    FILETIME created, ended, kernel, user;
    if (!GetThreadTimes(thread, &created, &ended, &kernel, &user)) {
        return 0;
    }
    const auto ticks = [](const FILETIME& time) {
        return (u64{time.dwHighDateTime} << 32) | time.dwLowDateTime;
    };
    return ticks(kernel) + ticks(user);
}

/// Whether the instruction before `address`, in the program's own code, is a call.
bool FollowsCall(u64 address, const Module& program) {
    if (address < program.begin + 0x1010 || address >= program.end) {
        return false;
    }
    std::array<u8, 8> code{};
    SIZE_T done = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address - 8),
                           code.data(), code.size(), &done)) {
        return false;
    }
    if (code[3] == 0xe8) {
        return true;
    }
    for (const int length : {2, 3, 4, 6, 7}) {
        if (code[8 - length] == 0xff && ((code[9 - length] >> 3) & 7) == 2) {
            return true;
        }
    }
    return false;
}

std::string Report() {
    // Everything that needs a lock or memory comes before or after a thread is stopped, never
    // while it is: it may hold the lock.
    const std::vector<Module> modules = Modules();
    const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    Module program{base, base, ""};
    for (const Module& module : modules) {
        if (module.begin == base) {
            program = module;
        }
    }
    std::vector<Stopped> threads;
    std::vector<HANDLE> handles;
    const DWORD own_process = GetCurrentProcessId();
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != own_process ||
            entry.th32ThreadID == GetCurrentThreadId()) {
            continue;
        }
        const HANDLE handle =
            OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                       entry.th32ThreadID);
        if (handle == nullptr) {
            continue;
        }
        Stopped thread;
        thread.id = entry.th32ThreadID;
        PWSTR name = nullptr;
        if (SUCCEEDED(GetThreadDescription(handle, &name)) && name != nullptr) {
            for (const wchar_t* at = name; *at != 0; ++at) {
                thread.name += *at < 128 ? static_cast<char>(*at) : '?';
            }
            LocalFree(name);
        }
        thread.cpu_ms = CpuTime(handle);
        thread.stack.resize(2048);
        threads.push_back(std::move(thread));
        handles.push_back(handle);
    }
    CloseHandle(snapshot);
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    for (size_t i = 0; i < threads.size(); ++i) {
        Stopped& thread = threads[i];
        thread.cpu_ms = (CpuTime(handles[i]) - thread.cpu_ms) / 10'000;
        alignas(16) CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (SuspendThread(handles[i]) == static_cast<DWORD>(-1)) {
            continue;
        }
        if (GetThreadContext(handles[i], &context)) {
            thread.rip = context.Rip;
            MEMORY_BASIC_INFORMATION area{};
            if (VirtualQuery(reinterpret_cast<const void*>(context.Rsp), &area, sizeof(area)) != 0) {
                const u64 end = reinterpret_cast<u64>(area.BaseAddress) + area.RegionSize;
                SIZE_T done = 0;
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(context.Rsp),
                                  thread.stack.data(),
                                  (std::min)(end - context.Rsp, u64{thread.stack.size() * 8}),
                                  &done);
                thread.words = done / 8;
            }
        }
        ResumeThread(handles[i]);
    }
    std::string text;
    for (size_t i = 0; i < threads.size(); ++i) {
        CloseHandle(handles[i]);
        const Stopped& thread = threads[i];
        std::string at = fmt::format("{:x}", thread.rip);
        for (const Module& module : modules) {
            if (thread.rip >= module.begin && thread.rip < module.end) {
                at = fmt::format("{}+{:x}", module.name, thread.rip - module.begin);
            }
        }
        text += fmt::format("{} \"{}\" {} ms of 300, at {}:", thread.id, thread.name, thread.cpu_ms,
                            at);
        size_t shown = 0;
        for (size_t word = 0; word < thread.words && shown < 24; ++word) {
            if (FollowsCall(thread.stack[word], program)) {
                text += fmt::format(" {:x}", thread.stack[word] - base);
                ++shown;
            }
        }
        text += '\n';
    }
    return text;
}

void Append(const std::wstring& file, const std::string& text) {
    const HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD done = 0;
    WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &done, nullptr);
    CloseHandle(handle);
}

} // Anonymous namespace

void ExpectFrames(bool expected) {
    frames_expected.store(expected, std::memory_order_relaxed);
}

void ExpectEnd(bool expected) {
    end_expected.store(expected, std::memory_order_relaxed);
}

void StartHangReport(const std::filesystem::path& file) {
    static std::jthread watcher([path = file.wstring()](std::stop_token stop) {
        Common::SetCurrentThreadName("HangReport");
        u64 last = 0;
        int still = 0;
        int reports = 0;
        int ending = 0;
        while (!stop.stop_requested() && reports < 6) {
            std::this_thread::sleep_for(std::chrono::milliseconds{500});
            // A game that doesn't close: before the window gives up waiting for it.
            if (!end_expected.load(std::memory_order_relaxed)) {
                ending = 0;
            } else if (++ending == 12) {
                ++reports;
                Append(path, fmt::format("== {} the game does not close after {} s\n{}\n",
                                         std::time(nullptr), ending / 2, Report()));
                LOG_ERROR(Frontend, "The game does not close: threads written to the hang report");
            }
            const u64 frames = Nx2Live::g_frames.load(std::memory_order_relaxed);
            // Nothing before a game's first picture: loading takes the time it takes.
            if (frames != last || frames == 0 ||
                !frames_expected.load(std::memory_order_relaxed)) {
                last = frames;
                still = 0;
                continue;
            }
            // After 10 s, and once more after 30 to see what moved in between.
            if (++still == 20 || still == 60) {
                ++reports;
                const std::time_t now = std::time(nullptr);
                Append(path, fmt::format("== {} no picture for {} s, after {} pictures\n{}\n", now,
                                         still / 2, frames, Report()));
                LOG_ERROR(Frontend, "No picture for {} s: threads written to the hang report",
                          still / 2);
            }
        }
    });
}

} // namespace Common::Windows
