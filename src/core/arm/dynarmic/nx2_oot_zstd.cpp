// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/arm/dynarmic/nx2_guest_code.h"
#include "core/arm/dynarmic/nx2_oot_zstd.h"
#include "core/arm/dynarmic/zstd143/nx2_zstd143.h"
#include "core/memory.h"
#include "dynarmic/interface/A64/a64.h"

namespace Core::Nx2OotZstd {
namespace {

/// ZSTD_decompressBlock_internal's start, and its caller after it (the state's layout is in both).
constexpr std::array<u32, 28> BlockCode{
    0xd351fc88, 0xb5002de8, 0xd503237f, 0xd10403ff, 0xa90a7bfd, 0xa90b6ffc, 0xa90c67fa,
    0xa90d5ff8, 0xa90e57f6, 0xa90f4ff4, 0x910283fd, 0xaa0403f5, 0xf1000c9f, 0x54002a63,
    0x528d0788, 0xaa0303f6, 0xaa0203f7, 0xaa0103f3, 0xaa0003f4, 0x8b08001a, 0x39400068,
    0x12000519, 0x7100073f, 0x5400190d, 0x71000b3f, 0x54001d81, 0xf10016bf, 0x540028a3};
constexpr std::array<u32, 8> AfterCode{ // ldr x8, [x21, #28824] is the third
    0xb101e01f, 0x54002648, 0xf9784ea8, 0x8b000108, 0xf9384ea8, 0xb9400748, 0x35002828, 0xb9401b48};
constexpr size_t StateSize = NX2_ZSTD143_STATE;
constexpr size_t BlockMax = 128 * 1024;
constexpr size_t PrefixStart = 28752, VirtualStart = 28760, DictEnd = 28768, LitPtr = 28952,
                 ContentSize = 28784, WindowSize = 28792,
                 Bmi2 = 29008;
// Literal lengths, match lengths, offsets (in the order of the state's pointers), literals.
constexpr std::array<size_t, 4> TableOffset{32, 6192, 4136, 10296};
constexpr std::array<size_t, 4> TableSize{4104, 4104, 2056, 16388};
constexpr std::array<size_t, 3> DefaultSize{520, 520, 264};

int Mode() {
    static const int mode = [] {
        const char* value = std::getenv("EDEN_NX2_OOT_ZSTD");
        return value != nullptr ? std::atoi(value) : 1;
    }();
    return mode;
}

struct Stats {
    std::atomic<u64> blocks{}, bytes{}, aside{}, fallback{}, errors{}, ns{}, checked{}, wrong{};
    std::atomic<u64> shadowed{}, refilled{};
    std::array<std::atomic<u64>, 6> why{};
    std::atomic<s64> next_report{};
};
Stats g_stats;

struct Worker { // One per host thread: each emulated core has its own.
    std::unique_ptr<u8[]> state{new u8[Nx2Zstd143_ContextSize()]{}};
    std::vector<u8> source, output;
    std::array<std::vector<u8>, 4> tables;
};

/// A frame whose output is scattered over host memory: its last bytes, in one piece.
struct Shadow {
    u64 dctx{}, prefix{}, end{}, used{};
    u64 filled{};
    std::vector<u8> bytes;
    bool busy{};
};
std::mutex g_shadow_mutex;
std::array<Shadow, 6> g_shadows;
u64 g_shadow_clock{};
/// How far back a block may look here. A frame that looks further gives an error, and the guest's
/// own decoder does that block.
constexpr u64 WindowMax = u64{32} << 20;

Shadow* TakeShadow(u64 dctx) {
    std::scoped_lock lock{g_shadow_mutex};
    Shadow* best = nullptr;
    for (Shadow& shadow : g_shadows) {
        if (shadow.busy) {
            continue;
        }
        if (shadow.dctx == dctx) {
            best = &shadow;
            break;
        }
        if (best == nullptr || shadow.used < best->used) {
            best = &shadow;
        }
    }
    if (best != nullptr) {
        best->busy = true;
        best->used = ++g_shadow_clock;
    }
    return best;
}
/// A block of this frame went another way: what was kept of it is out of date.
void DropShadow(u64 dctx) {
    std::scoped_lock lock{g_shadow_mutex};
    for (Shadow& shadow : g_shadows) {
        if (!shadow.busy && shadow.dctx == dctx) {
            shadow.dctx = 0;
        }
    }
}
void ReturnShadow(Shadow* shadow) {
    std::scoped_lock lock{g_shadow_mutex};
    shadow->busy = false;
}

struct Expected {
    std::vector<u8> bytes;
    // One block studied (EDEN_NX2_OOT_ZSTD_STUDY=<its size>)
    std::vector<u8> state, source, history, dictionary;
    u64 dctx{}, dst{}, dictionary_at{}, history_at{};
    bool through_shadow{}, history_cached{}, output_cached{}, contiguous{};
};
std::mutex g_expected_mutex;
std::unordered_map<u64, Expected> g_expected; // By the guest thread's stack pointer

template <typename T>
T Get(const u8* state, size_t offset) {
    T value;
    std::memcpy(&value, state + offset, sizeof(T));
    return value;
}
template <typename T>
void Put(u8* state, size_t offset, T value) {
    std::memcpy(state + offset, &value, sizeof(T));
}

void Report() {
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 next = g_stats.next_report.load(std::memory_order_relaxed);
    if (now < next || !g_stats.next_report.compare_exchange_strong(next, now + 10)) {
        return;
    }
    const double ms = static_cast<double>(g_stats.ns.load()) / 1e6;
    LOG_INFO(Core_ARM,
             "OoT zstd: {} blocks, {} MiB in {:.0f} ms ({:.0f} MiB/s), {} aside, {} left to the "
             "guest (state {}, table {}, range {}, source {}, dictionary {}, no shadow {}), {} through "
             "shadows ({} filled again), {} errors, {} checked, {} wrong",
             g_stats.blocks.load(), g_stats.bytes.load() >> 20, ms,
             static_cast<double>(g_stats.bytes.load()) / 1048576.0 / (std::max)(ms / 1000.0, 1e-9),
             g_stats.aside.load(), g_stats.fallback.load(), g_stats.why[0].load(),
             g_stats.why[1].load(), g_stats.why[2].load(), g_stats.why[3].load(),
             g_stats.why[4].load(), g_stats.why[5].load(), g_stats.shadowed.load(),
             g_stats.refilled.load(), g_stats.errors.load(),
             g_stats.checked.load(), g_stats.wrong.load());
}

/// Whether the guest's bytes are still the ones kept: its last bytes and places spread over the
/// window (another file decoded to the same place by a frame this code saw only a part of).
bool StillTheSame(Memory::Memory& memory, u64 dst, const u8* kept_end, u64 keep) {
    std::array<u8, 256> bytes;
    const auto same = [&](u64 back, size_t size) {
        return memory.ReadBlockUnsafe(dst - back, bytes.data(), size) &&
               std::memcmp(bytes.data(), kept_end - back, size) == 0;
    };
    if (!same((std::min)(keep, u64{256}), (std::min)(keep, u64{256}))) {
        return false;
    }
    if (keep >= 8192) {
        for (u64 i = 1; i <= 32; ++i) {
            if (!same(keep / 32 * i, 64)) {
                return false;
            }
        }
    }
    return true;
}

/// Decodes one block. False: nothing was changed, the guest does it.
bool Decode(Memory::Memory& memory, u64 dctx, u64 dst, u64 capacity, u64 src, u64 size, u64 stack,
            u64& result) {
    const auto leave = [](size_t why) {
        g_stats.why[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    static thread_local Worker worker;
    u8* const state = worker.state.get();
    if (size == 0 || size >= BlockMax || (dctx & 7) != 0 ||
        !memory.ReadBlockUnsafe(dctx, state, StateSize)) {
        return leave(0);
    }
    const u64 host_state = reinterpret_cast<u64>(state);
    std::array<u64, 4> guest_table{}, host_table{};
    for (size_t i = 0; i < 4; ++i) {
        const u64 at = guest_table[i] = Get<u64>(state, i * 8);
        if (at >= dctx && at < dctx + StateSize) {
            host_table[i] = at - dctx + host_state;
        } else {
            // A dictionary's table or a predefined one.
            if (at == 0) {
                return leave(1);
            }
            auto& copy = worker.tables[i];
            copy.resize(TableSize[i] + 64);
            const size_t offset = (16 - reinterpret_cast<uintptr_t>(copy.data())) & 15;
            if (!memory.IsValidVirtualAddressRange(at, TableSize[i]) ||
                !memory.ReadBlockUnsafe(at, copy.data() + offset, TableSize[i])) {
                return leave(1);
            }
            host_table[i] = reinterpret_cast<u64>(copy.data() + offset);
        }
        Put(state, i * 8, host_table[i]);
    }

    const u64 prefix = Get<u64>(state, PrefixStart);
    const u64 virtual_start = Get<u64>(state, VirtualStart);
    const u64 dict_end = Get<u64>(state, DictEnd);
    const u32 guest_bmi2 = Get<u32>(state, Bmi2);
    const u64 guest_literals = Get<u64>(state, LitPtr);
    if (dst < prefix || prefix < virtual_start || prefix == 0) {
        static std::atomic<int> logged{};
        if (logged.fetch_add(1) < 5) {
            LOG_INFO(Core_ARM, "OoT zstd: block at {:#x}, prefix {:#x}, virtual {:#x}, dict end {:#x}",
                     dst, prefix, virtual_start, dict_end);
        }
        return leave(2);
    }
    const u64 history = dst - prefix;
    const u64 content_size = Get<u64>(state, ContentSize);
    const u64 window = std::clamp<u64>(Get<u64>(state, WindowSize), 1024, WindowMax);
    const u64 keep = (std::min)(history, window);
    // Past the window the dictionary is out of reach.
    const u64 dictionary = keep == history ? prefix - virtual_start : 0;
    const u64 room = (std::min)(capacity, u64{BlockMax});

    bool source_cached = false;
    const u8* source = memory.GetHostSpan(src, size, source_cached);
    if (source == nullptr || source_cached) {
        worker.source.resize(BlockMax + 32);
        if (!memory.ReadBlockUnsafe(src, worker.source.data(), size)) {
            return leave(3);
        }
        source = worker.source.data();
    }
    bool history_cached = false;
    const u8* history_host =
        keep != 0 ? memory.GetHostSpan(dst - keep, keep, history_cached) : nullptr;
    const u8* dictionary_end = nullptr;
    if (dictionary != 0) {
        bool ignored = false;
        const u8* const begin = dictionary <= (u64{64} << 20)
                                    ? memory.GetHostSpan(dict_end - dictionary, dictionary, ignored)
                                    : nullptr;
        if (begin == nullptr) {
            return leave(4);
        }
        dictionary_end = begin + dictionary;
    }
    bool output_cached = false;
    u8* output = room != 0 ? memory.GetHostSpan(dst, room, output_cached) : nullptr;
    const bool verify = Mode() == 2;
    const bool direct = !verify && output != nullptr && !output_cached &&
                        (keep == 0 || history_host + keep == output);
    Shadow* shadow = nullptr;
    SCOPE_EXIT {
        if (shadow != nullptr) {
            ReturnShadow(shadow);
        }
    };
    const auto place = [&](const u8* begin) {
        const u64 start = reinterpret_cast<u64>(begin);
        Put(state, PrefixStart, start);
        Put(state, VirtualStart, start - dictionary);
        Put(state, DictEnd, reinterpret_cast<u64>(dictionary_end));
    };
    if (direct) {
        place(output - keep);
    } else if (keep != 0 && (history_host == nullptr || dictionary != 0)) {
        if ((shadow = TakeShadow(dctx)) == nullptr) {
            return leave(5);
        }
        std::vector<u8>& bytes = shadow->bytes;
        const bool goes_on = content_size != ~u64{0} && shadow->dctx == dctx &&
                             shadow->prefix == prefix && shadow->end == dst &&
                             shadow->filled >= keep && shadow->filled <= history &&
                             StillTheSame(memory, dst, shadow->bytes.data() + shadow->filled, keep);
        if (!goes_on) {
            g_stats.refilled.fetch_add(1, std::memory_order_relaxed);
            shadow->dctx = 0;
            if (bytes.size() < keep + BlockMax + 64) {
                bytes.resize(keep + (std::min)(window, u64{2} << 20) + BlockMax + 64);
            }
            if (!memory.ReadBlockUnsafe(dst - keep, bytes.data(), keep)) {
                return leave(5);
            }
            shadow->filled = keep;
        } else if (shadow->filled + BlockMax + 64 > bytes.size()) {
            if (shadow->filled == keep || bytes.size() < 2 * window + BlockMax + 64) {
                bytes.resize((std::min)(bytes.size() * 2, 2 * window) + BlockMax + 64);
            } else {
                std::memmove(bytes.data(), bytes.data() + shadow->filled - keep, keep);
                shadow->filled = keep;
            }
        }
        shadow->dctx = dctx;
        shadow->prefix = prefix;
        shadow->end = dst;
        output = bytes.data() + shadow->filled;
        // Only the window counts: the start of what is kept moves with it.
        place(output - keep);
    } else {
        // Decoded aside, with the bytes before it as an external dictionary, then written like any
        // other write: pages the GPU's caches watch have to be told first.
        worker.output.resize(BlockMax + 64);
        output = worker.output.data();
        const u64 before = keep != 0 ? keep : dictionary;
        Put(state, PrefixStart, reinterpret_cast<u64>(output));
        Put(state, VirtualStart, reinterpret_cast<u64>(output) - before);
        Put(state, DictEnd,
            keep != 0 ? reinterpret_cast<u64>(history_host + keep)
                      : reinterpret_cast<u64>(dictionary_end));
    }
    static const bool host_bmi2 = __builtin_cpu_supports("bmi2") != 0;
    Put<u32>(state, Bmi2, host_bmi2 ? 1 : 0);

    const size_t written =
        Nx2Zstd143_Block(state, output, static_cast<size_t>(room), source, static_cast<size_t>(size));
    if (Nx2Zstd143_IsError(written)) {
        if (shadow != nullptr) {
            shadow->dctx = 0;
        }
        g_stats.errors.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (shadow != nullptr) {
        g_stats.shadowed.fetch_add(1, std::memory_order_relaxed);
        shadow->end = dst + written;
        shadow->filled += written;
        if (history + written >= content_size) {
            // The frame is complete: another one decoded to the same place must not find it.
            shadow->dctx = 0;
        }
    } else {
        DropShadow(dctx);
    }
    if (verify) {
        std::scoped_lock lock{g_expected_mutex};
        Expected& expected = g_expected[stack];
        expected = {};
        expected.bytes.assign(output, output + written);
        static const size_t study = [] {
            const char* value = std::getenv("EDEN_NX2_OOT_ZSTD_STUDY");
            return value != nullptr ? static_cast<size_t>(std::atoll(value)) : size_t{0};
        }();
        if (study != 0 && written == study) {
            expected.state.resize(StateSize);
            memory.ReadBlockUnsafe(dctx, expected.state.data(), StateSize);
            expected.source.assign(source, source + size);
            expected.history.resize(keep);
            memory.ReadBlockUnsafe(dst - keep, expected.history.data(), keep);
            expected.dictionary.resize(dictionary);
            memory.ReadBlockUnsafe(dict_end - dictionary, expected.dictionary.data(), dictionary);
            expected.dctx = dctx;
            expected.dst = dst;
            expected.history_at = dst - keep;
            expected.dictionary_at = dict_end - dictionary;
            expected.through_shadow = shadow != nullptr;
            expected.history_cached = history_cached;
            expected.output_cached = output_cached;
            expected.contiguous = history_host != nullptr;
        }
        return false;
    }
    if (direct) {
        memory.NoteHostSpanWrite(dst, written);
    } else if (shadow != nullptr) {
        if (!memory.WriteBlock(dst, output, written)) {
            shadow->dctx = 0;
            return false;
        }
    } else {
        g_stats.aside.fetch_add(1, std::memory_order_relaxed);
        if (!memory.WriteBlock(dst, output, written)) {
            return false;
        }
    }

    for (size_t i = 0; i < 4; ++i) {
        const u64 now = Get<u64>(state, i * 8);
        if (now >= host_state && now < host_state + StateSize) {
            Put(state, i * 8, now - host_state + dctx);
        } else if (i < 3 && now == reinterpret_cast<u64>(Nx2Zstd143_DefaultTable(static_cast<int>(i)))) {
            // The game's own copy of a predefined table is unknown: put it in the state.
            std::memcpy(state + TableOffset[i], reinterpret_cast<const void*>(now), DefaultSize[i]);
            Put(state, i * 8, dctx + TableOffset[i]);
        } else {
            Put(state, i * 8, guest_table[i]);
        }
    }
    Put(state, PrefixStart, prefix);
    Put(state, VirtualStart, virtual_start);
    Put(state, DictEnd, dict_end);
    Put(state, Bmi2, guest_bmi2);
    Put(state, LitPtr, guest_literals); // Set again by every block before it is read
    memory.WriteBlock(dctx, state, StateSize);
    g_stats.bytes.fetch_add(written, std::memory_order_relaxed);
    result = written;
    return true;
}

} // Anonymous namespace

void Patch(std::span<u8> main_text) {
    if (Mode() == 0) {
        LOG_INFO(Core_ARM, "OoT zstd: off");
        return;
    }
    const auto block = Nx2GuestCode::Find(main_text, BlockCode, 0);
    const auto after = Nx2GuestCode::Find(main_text, AfterCode, 2);
    if (!block || !after) {
        LOG_WARNING(Core_ARM, "OoT zstd: not found in this version, not used");
        return;
    }
    const auto put = [&](u32 offset, u32 svc) {
        const u32 word = 0xd4000001 | (svc << 5);
        std::memcpy(main_text.data() + offset, &word, 4);
    };
    put(*block, BlockSvc);
    if (Mode() == 2) {
        put(*after + 8, CheckSvc);
    }
    LOG_INFO(Core_ARM, "OoT zstd: native blocks in place at {:#x} (mode {})", *block, Mode());
}

void Call(u32 svc, Dynarmic::A64::Jit& jit, Memory::Memory& memory) {
    if (svc == BlockSvc) {
        const auto begin = std::chrono::steady_clock::now();
        u64 result = 0;
        const bool done = Decode(memory, jit.GetRegister(0), jit.GetRegister(1), jit.GetRegister(2),
                                 jit.GetRegister(3), jit.GetRegister(4), jit.GetSP(), result);
        if (done) {
            g_stats.blocks.fetch_add(1, std::memory_order_relaxed);
            g_stats.ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                      std::chrono::steady_clock::now() - begin)
                                                      .count()),
                                 std::memory_order_relaxed);
            jit.SetRegister(0, result);
            jit.SetPC(jit.GetRegister(30));
        } else {
            g_stats.fallback.fetch_add(1, std::memory_order_relaxed);
            jit.SetRegister(8, jit.GetRegister(4) >> 17);
        }
        Report();
        return;
    }
    // Mode 2, after the guest's own block: x0 bytes at x23.
    Expected expected;
    bool known = false;
    {
        std::scoped_lock lock{g_expected_mutex};
        if (const auto it = g_expected.find(jit.GetSP()); it != g_expected.end()) {
            expected = std::move(it->second);
            g_expected.erase(it);
            known = true;
        }
    }
    if (known) {
        const u64 size = jit.GetRegister(0);
        std::vector<u8> bytes(size <= BlockMax ? size : 0);
        const bool right = size == expected.bytes.size() &&
                           memory.ReadBlockUnsafe(jit.GetRegister(23), bytes.data(), bytes.size()) &&
                           bytes == expected.bytes;
        g_stats.checked.fetch_add(1, std::memory_order_relaxed);
        if (!right && g_stats.wrong.fetch_add(1, std::memory_order_relaxed) < 20) {
            LOG_ERROR(Core_ARM, "OoT zstd: {} bytes at {:#x}, the native decoder gave {}", size,
                      jit.GetRegister(23), expected.bytes.size());
            size_t first = 0;
            while (first < (std::min)(bytes.size(), expected.bytes.size()) &&
                   bytes[first] == expected.bytes[first]) {
                ++first;
            }
            std::string rows;
            size_t count = 0, last = 0;
            for (size_t i = 0; i < (std::min)(bytes.size(), expected.bytes.size()); ++i) {
                if (bytes[i] != expected.bytes[i]) {
                    last = i;
                    if (++count <= 24) {
                        rows += fmt::format(" {:x}:{:02x}/{:02x}", i, bytes[i], expected.bytes[i]);
                    }
                }
            }
            // Read once more: a write by someone else goes on, a decoding error stays.
            std::vector<u8> again(bytes.size());
            memory.ReadBlockUnsafe(jit.GetRegister(23), again.data(), again.size());
            if (!expected.state.empty()) {
                const auto changed = [&](u64 at, const std::vector<u8>& before) {
                    std::vector<u8> now(before.size());
                    memory.ReadBlockUnsafe(at, now.data(), now.size());
                    return now != before;
                };
                LOG_ERROR(Core_ARM,
                          "OoT zstd study: dst {:#x}, history {} (cached {}, contiguous {}, changed "
                          "{}), dictionary {} (changed {}), shadow {}, output cached {}",
                          expected.dst, expected.history.size(), expected.history_cached,
                          expected.contiguous, changed(expected.history_at, expected.history),
                          expected.dictionary.size(),
                          changed(expected.dictionary_at, expected.dictionary),
                          expected.through_shadow, expected.output_cached);
                const auto dir = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir);
                const auto dump = [&](const char* name, const std::vector<u8>& data) {
                    std::ofstream file{dir / name, std::ios::binary};
                    file.write(reinterpret_cast<const char*>(data.data()),
                               static_cast<std::streamsize>(data.size()));
                };
                dump("zst_state.bin", expected.state);
                dump("zst_source.bin", expected.source);
                dump("zst_history.bin", expected.history);
                dump("zst_dictionary.bin", expected.dictionary);
                dump("zst_native.bin", expected.bytes);
                dump("zst_guest.bin", bytes);
                std::vector<u8> tables(4 * 32 * 1024);
                for (size_t i = 0; i < 4; ++i) {
                    memory.ReadBlockUnsafe(Get<u64>(expected.state.data(), i * 8),
                                           tables.data() + i * 32 * 1024, TableSize[i]);
                }
                dump("zst_tables.bin", tables);
            }
            LOG_ERROR(Core_ARM, "OoT zstd: {} bytes differ, {:#x} to {:#x} (now {}):{}", count, first,
                      last, again == expected.bytes ? "equal" : again == bytes ? "same" : "changed",
                      rows);
        }
    }
    jit.SetRegister(8, memory.Read64(jit.GetRegister(21) + 28824));
}

} // namespace Core::Nx2OotZstd
