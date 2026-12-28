// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Diagnostic: every guest thread switch, wait, wake and system call of about a second, written to
// <log>/sched_trace.bin when debug knob 2 is set (nx2_gsv.h's present starts and ends it). Read by
// scripts that walk a frame's critical path backwards from its present.

#include <array>
#include <atomic>
#include <chrono>
#include <memory>

#include "common/common_types.h"

namespace Common::Nx2SchedTrace {

enum class Type : u8 { Switch = 1, Wait = 2, Wake = 3, SvcIn = 4, SvcOut = 5, Present = 6, Gpu = 7, Host = 8 };

struct Event {
    u64 time_ns;
    Type type;
    u8 core;     ///< emulated core, 255 for a host thread
    u16 extra;   ///< wait reason, system call
    u32 thread;  ///< who runs / waits / is woken
    u64 a;       ///< previous thread / waker / argument
    u64 b;
};
static_assert(sizeof(Event) == 32);

constexpr size_t Capacity = size_t{1} << 21;
inline std::atomic<bool> g_recording{};
inline std::unique_ptr<Event[]> g_events;
inline std::atomic<u64> g_count{};

[[nodiscard]] inline bool On() {
    return g_recording.load(std::memory_order_relaxed);
}
[[nodiscard]] inline u64 Now() {
    return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
}
inline void Note(Type type, u32 core, u32 thread, u16 extra = 0, u64 a = 0, u64 b = 0) {
    const u64 index = g_count.fetch_add(1, std::memory_order_relaxed);
    if (index < Capacity) {
        g_events[index] = {Now(), type, static_cast<u8>(core), extra, thread, a, b};
    }
}

/// Cycles the calling host thread has really run (0 off Windows): less than the time that passed
/// when the system ran something else on its processor.
[[nodiscard]] u64 ThreadCycles();

/// Type::Host events: a guest core held up by the emulator for over 100 us, noted when it ends.
/// extra = one of these; a: ns; b: address.
enum class Hold : u16 { Write = 1, Read = 2, Jit = 3 };
class HoldScope {
public:
    explicit HoldScope(Hold kind_, u64 address_)
        : kind{kind_}, address{address_}, begin{On() ? Now() : 0} {}
    ~HoldScope() {
        if (begin != 0) [[unlikely]] {
            const u64 took = Now() - begin;
            if (took > 100'000) {
                Note(Type::Host, 255, 0, static_cast<u16>(kind), took, address);
            }
        }
    }
    HoldScope(const HoldScope&) = delete;
    HoldScope& operator=(const HoldScope&) = delete;

private:
    Hold kind;
    u64 address;
    u64 begin;
};

/// Type::Gpu events: what the GPU threads do (extra = one of these).
enum class Gpu : u16 {
    Submit = 1,     ///< a guest thread queued a command list; a: number, b: entries
    FrontList,      ///< the front starts a list; a: number
    FrontDone,      ///< ... has parsed it
    BackDone,       ///< the back has run it
    BackIdle,       ///< the back has nothing to run
    BackBusy,       ///< ... has work again
    FrontWait,      ///< the front waits for the back; a: drain site
    FrontWaited,    ///< ... no longer
    FrontIdle,      ///< the front has no command
    FrontCommand,   ///< ... got one
    FrontSuspended, ///< a channel waits on a semaphore and there is no other command
    FrontResumed,   ///< a suspended channel went on
    Syncpoint,      ///< guest increment; a: id, b: new value
    HostSubmit,     ///< vkQueueSubmit; a: tick
    FenceDone,      ///< the fencing thread released fences; a: how many
    SyncptArmed,    ///< nx2:gsv answered an armed syncpoint wait; a: id, b: 1 by the poll
    ChannelRun,     ///< the front parses a channel; a: channel, b: 1 when resumed
    ChannelStop,    ///< ... stopped; a: channel, b: 1 when it waits on a semaphore
    Acquire,        ///< an acquire suspends its channel; a: device address, b: value
    Release,        ///< the front parsed a release; a: device address, b: value
    Refresh,        ///< command words copied again after a suspension; a: words, b: ns
    ListCopyWait,   ///< the front waits for the host GPU's copy of a command list; a: tick
    ListCopyDone,
    AsyncWrite,     ///< the front parsed a write that lands late; a: device address, b: size
    AcquireDrain,   ///< an acquire waits for the whole back; a: device address, b: value wanted
    AcquirePass,    ///< the front passed an acquire; a: device address, b: value wanted | the
                    ///< word << 32; thread: 1 release queued, 2 read, 3 drained, 4 fences, 5 resumed
    Dispatch,       ///< the back records a dispatch; a: program, b: channel's memory
    ListWrite,      ///< ... that writes a page of GPU-written draw counts; a: page, b: program
    CountDraw,      ///< the back draws with a GPU-written count; a: its device address
    Reduction,      ///< a QMD release advanced a word; a: device address, b: new value | payload << 32
    QmdSignal,      ///< the back runs a QMD action; a: QMD, b: argument
    QmdLoad,        ///< ... loaded it; a: QMD, b: dependencies left
    QmdCount,       ///< ... counted a dependency; b: left
    QmdDefer,       ///< ... counted one for a QMD that is not scheduled; b: total kept
    QmdRun,         ///< ... ran it
};
inline void NoteGpu(Gpu event, u64 a = 0, u64 b = 0, u32 thread = 0) {
    if (On()) [[unlikely]] {
        Note(Type::Gpu, 255, thread, static_cast<u16>(event), a, b);
    }
}

} // namespace Common::Nx2SchedTrace
