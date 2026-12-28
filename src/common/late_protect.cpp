// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <utility>

#include "common/host_memory.h"
#include "common/late_protect.h"

namespace Common::LateProtect {
namespace {

struct Entry {
    size_t begin, end;
    std::shared_ptr<Ticket> ticket;
};
struct List {
    std::mutex mutex; ///< Taken before a ticket's, never after
    std::vector<Entry> entries;
    std::atomic<size_t> count{};
};
List& GetList() {
    // Never destroyed: a thread may still run while the process exits.
    static List* const list = new List;
    return *list;
}

thread_local std::shared_ptr<Ticket>* collecting = nullptr;

} // Anonymous namespace

bool Enabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_LATE_PROTECT");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

void Ticket::Run() {
    size_t done = 0;
    {
        std::scoped_lock lock{mutex};
        for (const Range& range : ranges) {
            range.memory->ProtectNow(range.offset, range.length, range.perm);
        }
        done = ranges.size();
        ranges.clear();
    }
    if (done == 0) {
        return;
    }
    // Entries are in the order the ticket got them: the first ones are those that ran.
    List& list = GetList();
    std::scoped_lock lock{list.mutex};
    std::erase_if(list.entries, [&](const Entry& entry) {
        if (entry.ticket.get() != this || done == 0) {
            return false;
        }
        --done;
        return true;
    });
    list.count.store(list.entries.size(), std::memory_order_release);
}

Collect::Collect() {
    collecting = &ticket;
}

Collect::~Collect() {
    collecting = nullptr;
}

std::shared_ptr<Ticket> Collect::Finish() {
    collecting = nullptr;
    return std::move(ticket);
}

bool Take(HostMemory* memory, size_t offset, size_t length, MemoryPermission perm) {
    if (collecting == nullptr) {
        return false;
    }
    if (*collecting == nullptr) {
        *collecting = std::make_shared<Ticket>();
    }
    Ticket& ticket = **collecting;
    List& list = GetList();
    std::scoped_lock lock{list.mutex};
    {
        std::scoped_lock ticket_lock{ticket.mutex};
        ticket.ranges.push_back({memory, offset, length, perm});
    }
    list.entries.push_back({offset, offset + length, *collecting});
    list.count.store(list.entries.size(), std::memory_order_release);
    return true;
}

bool Pending() {
    return GetList().count.load(std::memory_order_acquire) != 0;
}

void Settle(size_t offset, size_t length) {
    if (!Pending()) {
        return;
    }
    std::vector<std::shared_ptr<Ticket>> found;
    {
        List& list = GetList();
        std::scoped_lock lock{list.mutex};
        for (const Entry& entry : list.entries) {
            if (entry.begin < offset + length && offset < entry.end &&
                (found.empty() || found.back() != entry.ticket)) {
                found.push_back(entry.ticket);
            }
        }
    }
    for (const auto& ticket : found) {
        ticket->Run();
    }
}

} // namespace Common::LateProtect
