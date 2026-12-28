// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

#include "common/common_types.h"

namespace Common {
class HostMemory;
enum class MemoryPermission : u32;

/// v509: write protection of a new texture's guest memory, done by another thread. Windows takes
/// 0.25 us for each page: 125 ms of the GPU back thread for the 1.9 GiB that arrive with an area of
/// Ocarina of Time.
///
/// Until a ticket has run, the game's writes to its pages go unnoticed. So nothing may read them
/// for the GPU before: who tracks memory late runs the ticket before it reads (Ticket::Run, from
/// any thread; it returns once the pages are protected). Everything else that changes or relies
/// on the protection of the same pages runs it first by itself (Settle).
/// EDEN_NX2_LATE_PROTECT=0: at once, as before.
namespace LateProtect {

class Ticket {
public:
    /// Protects the pages, or waits for the thread that does. Nothing once done.
    void Run();

private:
    friend class Collect;
    friend bool Take(HostMemory* memory, size_t offset, size_t length, MemoryPermission perm);
    struct Range {
        HostMemory* memory;
        size_t offset, length;
        MemoryPermission perm;
    };
    std::mutex mutex; ///< Held while protecting
    std::vector<Range> ranges;
};

[[nodiscard]] bool Enabled();

/// While it lives, the protection changes this thread asks for go to a ticket.
class Collect {
public:
    Collect();
    ~Collect();
    Collect(const Collect&) = delete;
    Collect& operator=(const Collect&) = delete;
    /// Null when nothing was to protect.
    [[nodiscard]] std::shared_ptr<Ticket> Finish();

private:
    std::shared_ptr<Ticket> ticket;
};

/// For HostMemory::Protect: whether a Collect of this thread took it.
bool Take(HostMemory* memory, size_t offset, size_t length, MemoryPermission perm);

/// Whether some ticket has yet to run.
[[nodiscard]] bool Pending();
/// Runs the tickets with a page in the range.
void Settle(size_t offset, size_t length);

} // namespace LateProtect
} // namespace Common
