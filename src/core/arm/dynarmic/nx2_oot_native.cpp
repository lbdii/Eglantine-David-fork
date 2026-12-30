// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "common/nx2_gpu_results.h"
#include "common/logging.h"
#include "core/arm/dynarmic/nx2_guest_code.h"
#include "core/arm/dynarmic/nx2_oot_native.h"
#include "core/hle/service/nx2_oot_time.h"
#include "core/memory.h"
#include "dynarmic/interface/A64/a64.h"
#include "video_core/nx2_debug_control.h"

namespace Core::Nx2OotNative {
namespace {

int Mode() {
    static const int mode = [] {
        const char* value = std::getenv("EDEN_NX2_OOT_NATIVE");
        return value != nullptr ? std::atoi(value) : 1;
    }();
    return mode;
}

/// A value the guest's loop reads: [base + offset], or [[base + pointer] + offset].
struct Place {
    u32 base{}; ///< 31: the stack pointer.
    s32 pointer{};
    s32 offset{};
    bool indirect{};
};

/// One binary search of the query engine, as this version of the game compiled it. The game has one
/// or two pairs of them (lower and upper bound), with their own registers.
struct SearchLoop {
    u32 start{}, end{};
    bool upper{};
    u32 low{}, high{}, middle{}, flag{}, index{}, reader_a{}, reader_b{};
    Place type, key;
    u32 check{};      ///< Mode 2: the instruction after the loop where the result is compared.
    u32 check_word{}; ///< 0: none known.
};
constexpr u32 FirstSearchSvc = 0x7e20, FirstSearchCheckSvc = 0x7e28, MaxSearches = 8;
std::array<SearchLoop, MaxSearches> g_searches;
u32 g_search_count{};

constexpr u32 QueuedSvc = 0x7e03, QueuedCheckSvc = 0x7e06;
/// The walk through the ring of queued names, x20 the ring, x27 the name, x21 an entry's size.
constexpr std::array<u32, 54> QueuedCode{
    0x91000b69, 0x2a1f03e8, 0x14000005, 0xb940128a, 0x11000508, 0x6b0a011f, 0x54000bea, 0x29412e8c,
    0xf940028a, 0x0b08016b, 0x6b0c017f, 0x1a8cb3ec, 0x4b0c016b, 0x9b35296a, 0xf940014b, 0xb980094c,
    0x8b0c016b, 0x381ff17f, 0xf940014a, 0xeb0a037f, 0x54ff5f00, 0x5280002c, 0x9100094a, 0xaa0903eb,
    0x72a0080c, 0x385fe16d, 0x385fe14e, 0x6b0e01bf, 0x54fffce1, 0x34ff5ded, 0x385ff16d, 0x385ff14e,
    0x6b0e01bf, 0x54fffc41, 0x34ff5d4d, 0x3940016d, 0x3940014e, 0x6b0e01bf, 0x54fffba1, 0x34ff5cad,
    0x3940056d, 0x3940054e, 0x6b0e01bf, 0x54fffb01, 0x34ff5c0d, 0x3940096d, 0x3940094e, 0x6b0e01bf,
    0x54fffa61, 0x34ff5b6d, 0xf100158c, 0x9100154a, 0x9100156b, 0x54fffc81};
constexpr u32 QueuedNoneBranch = 6 * 4, QueuedFoundBranch = 20 * 4;
constexpr u32 QueuedNoneWord = 0x29412e89; ///< ldp w9, w11, [x20, #8]: the name is not queued.
u32 g_queued_loop{}, g_queued_found{}, g_queued_none{};

/// The frame loop's step, 60 / the target rate (see nx2_oot_time.h).
constexpr u32 FrameStepSvc = 0x7e13;
constexpr std::array<u32, 8> FrameStepCode{
    0x1e220c21, 0x1e201828, 0x37080289, 0x36100128, 0xf9425e60, 0x97e5a793, 0x9134e268, 0x52800409};

/// Where the auto exposure loads a measurement (see the header).
struct ExposureHook {
    u32 svc;
    std::array<u32, 8> code; ///< The load is the third instruction.
    u32 base;   ///< Register with the table's address.
    s32 index;  ///< Register added to it, or -1.
    u32 offset_bytes;
    u32 target; ///< Vector register loaded.
};
constexpr std::array ExposureHooks{
    ExposureHook{0x7e10,
                 {0xb9400508, 0x37180189, 0xbc686aa0, 0x52b87009, 0xbd431261,
                  0x1e270122, 0x52a77009, 0x1e222800},
                 21, 8, 0, 0},   // ldr s0, [x21, x8]
    ExposureHook{0x7e11,
                 {0x1e212000, 0x5400020d, 0xbd400e82, 0x52a77008, 0x1e213800,
                  0x1e270103, 0x1e230842, 0x1e222040},
                 20, -1, 12, 2}, // ldr s2, [x20, #0xc]
    ExposureHook{0x7e12,
                 {0xb9400508, 0x372000c9, 0xbc686a80, 0x52a77009, 0x1e270121,
                  0x1e210808, 0x14000004, 0xbd438668},
                 20, 8, 0, 0},   // ldr s0, [x20, x8]
};
struct ExposureState {
    std::atomic<u64> table{};
    std::atomic<u32> last{};
    std::atomic<u32> reused{}; ///< In a row.
    std::atomic<u32> results{}; ///< Of those that came back (Nx2GpuResults), the last used
};
/// A measurement missing for longer than that is really zero. (120 until v431: with frames held up
/// for seconds while Windows read memory back from the disk, the picture turned white.)
/// The third one is zero most of the time, for good: kept that long, a value read inside a house lit
/// the fields for minutes.
constexpr std::array<u32, 3> MaxReuse{36000, 36000, 3};
std::array<ExposureState, ExposureHooks.size()> g_exposure;

struct Stats {
    std::atomic<u64> searches{}, steps{}, queued{}, queued_names{}, fallback{}, checked{}, wrong{};
    std::atomic<s64> next_report{};
};
Stats g_stats;

/// Host bytes of a guest address, one page kept.
class Reader {
public:
    explicit Reader(Memory::Memory& memory_) : memory{memory_} {}

    const u8* At(u64 address) {
        const u64 wanted = address >> 12;
        if (wanted != page) {
            base = memory.GetPointerSilent(wanted << 12);
            page = wanted;
        }
        return base != nullptr ? base + (address & 0xfff) : nullptr;
    }
    template <typename T>
    bool Read(u64 address, T& value) {
        if ((address & (sizeof(T) - 1)) != 0) {
            return false;
        }
        const u8* const bytes = At(address);
        if (bytes == nullptr) {
            return false;
        }
        std::memcpy(&value, bytes, sizeof(T));
        return true;
    }

private:
    Memory::Memory& memory;
    const u8* base{};
    u64 page{~u64{0}};
};

struct Key {
    std::array<u8, 1024 + 16> bytes{};
    u32 size{}; ///< With the terminator.
};

bool LoadKey(Reader& reader, u64 address, Key& key) {
    for (u32 i = 0; i < 1024; ++i) {
        const u8* const byte = reader.At(address + i);
        if (byte == nullptr) {
            return false;
        }
        key.bytes[i] = *byte;
        if (*byte == 0) {
            key.size = i + 1;
            return true;
        }
    }
    return false;
}

/// strcmp(name, key): -1, 0 or 1; 2 when the name can't be read.
int Compare(Reader& reader, u64 name, const Key& key) {
    u32 i = 0;
    while (i < key.size) {
        const u8* const bytes = reader.At(name + i);
        if (bytes == nullptr) {
            return 2;
        }
        const u32 in_page = static_cast<u32>(0x1000 - ((name + i) & 0xfff));
        u32 left = (std::min)(in_page, key.size - i);
        const u8* a = bytes;
        const u8* b = key.bytes.data() + i;
        i += left;
        for (; left >= 8; left -= 8, a += 8, b += 8) {
            u64 x, y;
            std::memcpy(&x, a, 8);
            std::memcpy(&y, b, 8);
            // The key has no zero before its end, so equal bytes there can't hide the name's end.
            if (x != y) {
                const int shift = std::countr_zero(x ^ y) & ~7;
                return static_cast<u8>(x >> shift) < static_cast<u8>(y >> shift) ? -1 : 1;
            }
        }
        for (; left != 0; --left, ++a, ++b) {
            if (*a != *b) {
                return *a < *b ? -1 : 1;
            }
        }
    }
    return 0;
}

struct Table {
    u32 count{};
    u32 name_offset{}; ///< Where a record has the pointer to the string compared.
    u64 elements{};
    Key key;
};

/// Follows a table's own reader, `reader(out x8, record x1, column w2)`, for one column: the offset
/// of the string's pointer in the record when it does nothing but `out = {8 (string),
/// record->field}`, or -1. Only the handful of instructions these functions are made of.
s32 FollowReader(Memory::Memory& memory, u64 function, u32 column) {
    constexpr u64 Record = u64{1} << 60, Out = u64{1} << 61, Loaded = u64{1} << 62;
    std::array<u64, 32> regs{};
    regs[1] = Record;
    regs[8] = Out;
    regs[2] = column;
    s64 left = 0, right = 0; // The last comparison, 32 bits.
    bool typed = false;
    s32 offset = -1;
    u64 pc = function;
    for (u32 step = 0; step < 64; ++step, pc += 4) {
        const u8* const at = memory.GetPointerSilent(pc);
        if (at == nullptr) {
            return -1;
        }
        u32 word;
        std::memcpy(&word, at, 4);
        const u32 rd = word & 31, rn = (word >> 5) & 31, rm = (word >> 16) & 31;
        const u32 imm12 = (word >> 10) & 0xfff;
        const auto branch = [&] {
            pc = pc - 4 + static_cast<u64>(static_cast<s64>(
                              static_cast<s32>(*Nx2GuestCode::Target(word, 0))));
        };
        if (word == 0xd65f03c0) { // ret
            return typed ? offset : -1;
        } else if ((word & 0xffc0001f) == 0x7100001f) { // cmp wN, #imm
            left = static_cast<s64>(static_cast<u32>(regs[rn]));
            right = imm12;
        } else if ((word & 0xffc00000) == 0x51000000) { // sub wD, wN, #imm
            regs[rd] = static_cast<u32>(regs[rn]) - imm12;
        } else if ((word & 0xffe00000) == 0x52800000) { // mov wD, #imm
            regs[rd] = (word >> 5) & 0xffff;
        } else if ((word & 0xfc000000) == 0x14000000) { // b
            branch();
        } else if ((word & 0xff000000) == 0x34000000 || (word & 0xff000000) == 0x35000000) {
            if ((static_cast<u32>(regs[rd]) != 0) == ((word & 0x01000000) != 0)) { // cbz, cbnz
                branch();
            }
        } else if ((word & 0xff000010) == 0x54000000) { // b.cond
            const s64 a = static_cast<s32>(left), b = static_cast<s32>(right);
            bool taken = false;
            switch (word & 15) {
            case 0: taken = left == right; break;  // eq
            case 1: taken = left != right; break;  // ne
            case 2: taken = left >= right; break;  // hs
            case 3: taken = left < right; break;   // lo
            case 8: taken = left > right; break;   // hi
            case 9: taken = left <= right; break;  // ls
            case 10: taken = a >= b; break;        // ge
            case 11: taken = a < b; break;         // lt
            case 12: taken = a > b; break;         // gt
            case 13: taken = a <= b; break;        // le
            default: return -1;
            }
            if (taken) {
                branch();
            }
        } else if ((word & 0x9f000000) == 0x90000000 || (word & 0x9f000000) == 0x10000000) {
            const s64 imm = static_cast<s64>((static_cast<u64>((word >> 5) & 0x7ffff) << 2 |
                                              ((word >> 29) & 3)) << 43) >> 43; // adrp, adr
            regs[rd] = (word >> 31) != 0 ? (pc & ~u64{0xfff}) + static_cast<u64>(imm * 4096)
                                         : pc + static_cast<u64>(imm);
        } else if ((word & 0xffc00000) == 0x91000000) { // add xD, xN, #imm
            regs[rd] = regs[rn] + imm12;
        } else if ((word & 0xffe0fc00) == 0x38606800) { // ldrb wD, [xN, xM]
            const u8* const entry = memory.GetPointerSilent(regs[rn] + regs[rm]);
            if (regs[rn] >= Record || entry == nullptr) {
                return -1;
            }
            regs[rd] = *entry;
        } else if ((word & 0xffe0fc00) == 0x8b000800) { // add xD, xN, xM, lsl #2
            regs[rd] = regs[rn] + (regs[rm] << 2);
        } else if ((word & 0xfffffc1f) == 0xd61f0000) { // br
            pc = regs[rn] - 4;
        } else if ((word & 0xffc00000) == 0xf9400000 && regs[rn] == Record) { // ldr xD, [record]
            regs[rd] = Loaded | imm12 * 8;
        } else if ((word & 0xffc00000) == 0xb9000000 && regs[rn] == Out && imm12 == 0) {
            typed = regs[rd] == 8 && rd != 31; // str wD, [out]
        } else if ((word & 0xffc00000) == 0xf9000000 && regs[rn] == Out && imm12 == 1) {
            if ((regs[rd] & Loaded) == 0 || rd == 31) { // str xD, [out, #8]
                return -1;
            }
            offset = static_cast<s32>(regs[rd] & 0xffff);
        } else if (word != 0xd503201f && word != 0xd503245f) { // nop, bti c
            return -1;
        }
    }
    return -1;
}

s32 NameOffset(Memory::Memory& memory, u64 function, u32 column) {
    if (function >= (u64{1} << 40) || column >= 256) {
        return -1;
    }
    // function: 40 bits, column: 8, offset + 1: 16.
    static std::array<std::atomic<u64>, 256> known{};
    const u64 key = function | u64{column} << 40;
    auto& entry = known[((key * 0x9e3779b97f4a7c15ULL) >> 56) & 255];
    const u64 value = entry.load(std::memory_order_relaxed);
    if (value != 0 && (value & ((u64{1} << 48) - 1)) == key) {
        return static_cast<s32>(value >> 48) - 1;
    }
    const s32 offset = FollowReader(memory, function, column);
    if (entry.exchange(key | static_cast<u64>(offset + 1) << 48, std::memory_order_relaxed) == 0) {
        LOG_INFO(Core_ARM, "OoT native: table reader {:#x}, column {}: name at {}", function, column,
                 offset);
    }
    return offset;
}

u64 RegisterOf(const Dynarmic::A64::Jit& jit, u32 index) {
    return index == 31 ? jit.GetSP() : jit.GetRegister(index);
}

bool AddressOf(const Dynarmic::A64::Jit& jit, Reader& reader, const Place& place, u64& address) {
    address = RegisterOf(jit, place.base);
    if (place.indirect && !reader.Read(address + static_cast<s64>(place.pointer), address)) {
        return false;
    }
    address += static_cast<s64>(place.offset);
    return true;
}

/// The table and the key of the query the guest runs, when it looks a string up by the name each
/// record starts with a pointer to.
bool LoadQuery(Dynarmic::A64::Jit& jit, Memory::Memory& memory, const SearchLoop& loop,
               Table& table) {
    Reader reader{memory};
    const u64 index = jit.GetRegister(loop.index);
    u64 accessor{}, functions{}, function{}, key{}, key_at{}, type_at{};
    u32 column{}, type{};
    if (!reader.Read(index, table.count) || !reader.Read(index + 8, table.elements) ||
        !reader.Read(index + 16, accessor) || !reader.Read(index + 24, column) ||
        !AddressOf(jit, reader, loop.type, type_at) || !reader.Read(type_at, type) || type != 8 ||
        !AddressOf(jit, reader, loop.key, key_at) || !reader.Read(key_at, key) ||
        !reader.Read(accessor, functions) || !reader.Read(functions + 120, function)) {
        return false;
    }
    const s32 offset = NameOffset(memory, function, column);
    if (offset < 0) {
        return false;
    }
    table.name_offset = static_cast<u32>(offset);
    return table.count != 0 && LoadKey(reader, key, table.key);
}

struct Bound {
    u32 low{}, high{}, middle{};
    int last{};       ///< The last comparison.
    u64 last_name{};
};

/// The guest's own loop: `upper` moves past equal names.
bool Search(Memory::Memory& memory, const Table& table, bool upper, Bound& bound, u32& steps) {
    Reader elements{memory}, records{memory}, names{memory};
    while (static_cast<s32>(bound.low) < static_cast<s32>(bound.high)) {
        const u32 middle = (bound.low + bound.high) >> 1;
        u64 record{}, name{};
        if (!elements.Read(table.elements + u64{middle < table.count ? middle : 0} * 8, record) ||
            !records.Read(record + table.name_offset, name)) {
            return false;
        }
        const int order = Compare(names, name, table.key);
        if (order == 2) {
            return false;
        }
        bound.middle = middle;
        bound.last = order;
        bound.last_name = name;
        if (order < 0 || (upper && order == 0)) {
            bound.low = middle + 1;
        } else {
            bound.high = middle;
        }
        ++steps;
    }
    return true;
}

/// Whether the name at `name` is in the ring of queued names; false in `known` when unsure.
bool Queued(Memory::Memory& memory, u64 ring, u64 name, s32 entry_size, bool& known, u32& walked) {
    known = false;
    Reader reader{memory}, entries{memory}, names{memory};
    u64 base{};
    s32 capacity{}, first{}, count{};
    Key key;
    if (!reader.Read(ring, base) || !reader.Read(ring + 8, capacity) ||
        !reader.Read(ring + 12, first) || !reader.Read(ring + 16, count) || entry_size <= 0 ||
        !LoadKey(reader, name, key)) {
        return false;
    }
    for (s32 i = 0; i < count; ++i) {
        const s32 place = first + i;
        const u64 entry = base + static_cast<s64>(place - (place < capacity ? 0 : capacity)) *
                                     static_cast<s64>(entry_size);
        u64 text{};
        s32 length{};
        if (!entries.Read(entry, text) || !entries.Read(entry + 8, length)) {
            return false;
        }
        // The guest's loop ends every buffer with a zero first: there already, or it runs.
        const u8* const end = names.At(text + static_cast<s64>(length) - 1);
        if (end == nullptr || *end != 0) {
            return false;
        }
        ++walked;
        if (text == name) {
            known = true;
            return true;
        }
        const int order = Compare(names, text, key);
        if (order == 2) {
            return false;
        }
        if (order == 0) {
            known = true;
            return true;
        }
    }
    known = true;
    return false;
}

struct Pending { // Mode 2: what the guest's loop should find
    std::atomic<u64> stack{}; ///< The guest thread's stack pointer there: which thread it is.
    std::atomic<bool> lower{}, upper{}, queued{};
    Bound lower_bound, upper_bound;
    bool queued_found{};
};
std::array<Pending, 4096> g_pending;

/// The guest thread's own entry: threads change cores, and cores threads, inside the loops.
Pending& PendingOf(u64 stack) {
    const size_t start = (stack * 0x9e3779b97f4a7c15ULL) >> 52;
    for (size_t i = 0; i < g_pending.size(); ++i) {
        Pending& entry = g_pending[(start + i) % g_pending.size()];
        u64 owner = entry.stack.load();
        if (owner == stack || (owner == 0 && entry.stack.compare_exchange_strong(owner, stack)) ||
            owner == stack) {
            return entry;
        }
    }
    return g_pending[start];
}

void Check(const char* what, bool right, u64 expected, u64 got) {
    g_stats.checked.fetch_add(1, std::memory_order_relaxed);
    if (!right && g_stats.wrong.fetch_add(1, std::memory_order_relaxed) < 40) {
        LOG_ERROR(Core_ARM, "OoT native {}: {:#x} expected, the guest found {:#x}", what, expected,
                  got);
    }
}

void Report() {
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 next = g_stats.next_report.load(std::memory_order_relaxed);
    if (now < next || !g_stats.next_report.compare_exchange_strong(next, now + 20)) {
        return;
    }
    LOG_INFO(Core_ARM,
             "OoT native: {} searches ({} steps), {} queue walks ({} names), {} left to the guest, "
             "{} checked, {} wrong ({} stacks)",
             g_stats.searches.load(), g_stats.steps.load(), g_stats.queued.load(),
             g_stats.queued_names.load(), g_stats.fallback.load(), g_stats.checked.load(),
             g_stats.wrong.load(), std::ranges::count_if(g_pending, [](const Pending& entry) {
                 return entry.stack.load() != 0;
             }));
}

void PutSvc(std::span<u8> main_text, u32 offset, u32 svc) {
    const u32 word = 0xd4000001 | (svc << 5);
    std::memcpy(main_text.data() + offset, &word, 4);
}

/// Reads the search whose `add w8, low, high` is at `start`: its shape is always the same, its
/// registers are the compiler's choice.
std::optional<SearchLoop> ReadSearch(std::span<const u8> text, u32 start) {
    const auto at = [&](s32 instruction) {
        return Nx2GuestCode::WordAt(text, static_cast<u32>(static_cast<s32>(start) + instruction * 4));
    };
    SearchLoop loop{.start = start};
    loop.low = (at(0) >> 5) & 31;
    loop.high = (at(0) >> 16) & 31;
    loop.index = (at(1) >> 5) & 31;
    loop.middle = at(3) & 31;
    loop.reader_a = (at(10) >> 16) & 31;
    loop.reader_b = (at(12) >> 16) & 31;
    const u32 low = loop.low, high = loop.high, middle = loop.middle, index = loop.index;
    if (at(0) != (0x0b000008 | high << 16 | low << 5) ||  // add w8, low, high
        at(1) != (0xa9408009 | index << 5) ||             // ldp x9, x0, [index, #8]
        at(2) != (0xb9401802 | index << 5) ||             // ldr w2, [index, #24]
        at(3) != (0x53017d00 | middle) ||                 // lsr middle, w8, #1
        at(4) != (0xb9400008 | index << 5) ||             // ldr w8, [index]
        at(5) != (0x6b08001f | middle << 5) ||            // cmp middle, w8
        at(6) != (0x1a9f3008 | middle << 5) ||            // csel w8, middle, wzr, lo
        at(7) != 0xf8685921 ||                            // ldr x1, [x9, w8, uxtw #3]
        at(8) != 0xf9400008 || at(9) != 0xf9403d09 ||     // ldr x8, [x0]; ldr x9, [x8, #120]
        at(10) != (0xeb00013f | loop.reader_a << 16) ||   // cmp x9, reader_a
        (at(11) & 0xff00001f) != 0x54000000 ||            // b.eq
        at(12) != (0xeb00013f | loop.reader_b << 16) ||   // cmp x9, reader_b
        (at(13) & 0xff00001e) != 0x54000000 ||            // b.eq or b.ne
        (at(-2) != (0x6b00001f | high << 16 | low << 5) && // cmp low, high (or middle, its copy)
         at(-2) != (0x6b00001f | middle << 16 | low << 5)) ||
        (at(-1) & 0xff00001f) != 0x5400000a) {            // b.ge end
        return std::nullopt;
    }
    if (at(-5) == 0x7100011f &&                                           // cmp w8, #0
        at(-4) == (0x1a80a400 | middle << 16 | low << 5 | low) &&         // csinc low, low, middle, ge
        at(-3) == (0x1a80b000 | middle << 16 | high << 5 | high)) {       // csel high, high, middle, lt
        loop.upper = false;
    } else if (at(-6) == (0x11000400 | middle << 5 | low) &&              // add low, middle, #1
               (at(-5) & 0xffffffe0) == 0x52800020 &&                     // mov flag, #1
               at(-4) == (0x2a0003e0 | high << 16 | middle) &&            // mov middle, high
               at(-3) == (0x2a0003e0 | middle << 16 | high)) {            // mov high, middle
        loop.upper = true;
        loop.flag = at(-5) & 31;
    } else {
        return std::nullopt;
    }
    const auto end = Nx2GuestCode::Target(at(-1), start - 4);
    if (!end || *end + 16 > text.size()) {
        return std::nullopt;
    }
    loop.end = *end;

    // cmp type, #8; b.ne; ldr x8, [the value]; ldr x9, [the key]; cmp x8, x9
    s32 test = 14;
    while (test < 48 && !((at(test) & 0xfffffc1f) == 0x7100201f && at(test + 4) == 0xeb09011f)) {
        ++test;
    }
    const u32 key = at(test + 3);
    if (test == 48 || (at(test + 1) & 0xff00001f) != 0x54000001 || (key & 0xffc0001f) != 0xf9400009) {
        return std::nullopt;
    }
    loop.key = {.base = (key >> 5) & 31, .offset = static_cast<s32>(((key >> 10) & 0xfff) * 8)};
    const u32 type_register = (at(test) >> 5) & 31;
    s32 load = test - 1;
    while (load > test - 8 && (at(load) & 0xffc0001f) != (0xb9400000 | type_register)) {
        --load;
    }
    if (load == test - 8) {
        return std::nullopt;
    }
    loop.type = {.base = (at(load) >> 5) & 31,
                 .offset = static_cast<s32>(((at(load) >> 10) & 0xfff) * 4)};
    for (s32 i = load - 1; loop.type.base != 31 && i >= load - 3; --i) {
        const u32 word = at(i);
        const bool scaled = (word & 0xffc00000) == 0xf9400000;
        const bool unscaled = (word & 0xffe00c00) == 0xf8400000;
        if ((scaled || unscaled) && (word & 31) == loop.type.base) {
            loop.type.base = (word >> 5) & 31;
            loop.type.pointer = scaled ? static_cast<s32>(((word >> 10) & 0xfff) * 8)
                                       : static_cast<s32>(word << 11) >> 23;
            loop.type.indirect = true;
            break;
        }
    }
    // Registers the callee keeps, or x17 which nothing in the loop writes; others are scratch.
    const auto kept = [](u32 index_) { return index_ >= 17; };
    if (!kept(loop.type.base) || !kept(loop.key.base) || !kept(index)) {
        return std::nullopt;
    }

    for (u32 i = 0; i < 3 && loop.check_word == 0; ++i) {
        const u32 word = Nx2GuestCode::WordAt(text, loop.end + i * 4);
        if ((!loop.upper && i == 0 && (word & 0xffffffe0) == 0x531f7d00) || // lsr wN, w8, #31
            (loop.upper && word == (0x7100001f | low << 5)) ||              // cmp low, #0
            (loop.upper && i == 0 && word == (0xb9400008 | index << 5))) {  // ldr w8, [index]
            loop.check = loop.end + i * 4;
            loop.check_word = word;
        }
    }
    return loop;
}

void PatchExposure(std::span<u8> main_text) {
    if (const char* value = std::getenv("EDEN_NX2_OOT_EXPOSURE"); value && value[0] == '0') {
        return;
    }
    std::array<u32, ExposureHooks.size()> sites{};
    for (size_t i = 0; i < ExposureHooks.size(); ++i) {
        const auto found = Nx2GuestCode::Find(main_text, ExposureHooks[i].code, 2);
        if (!found) {
            LOG_WARNING(Core_ARM, "OoT exposure: load {} not found in this version, not used", i);
            return;
        }
        sites[i] = *found + 8;
    }
    for (size_t i = 0; i < ExposureHooks.size(); ++i) {
        PutSvc(main_text, sites[i], ExposureHooks[i].svc);
    }
    LOG_INFO(Core_ARM, "OoT exposure: in place ({:#x}, {:#x}, {:#x})", sites[0], sites[1], sites[2]);
}

void LoadMeasurement(const ExposureHook& hook, Dynarmic::A64::Jit& jit, Memory::Memory& memory) {
    auto& state = g_exposure[hook.svc - ExposureHooks[0].svc];
    auto& stats = VideoCore::Nx2Debug::g_measurements;
    const u64 table = jit.GetRegister(hook.base) + hook.offset_bytes +
                      (hook.index >= 0 ? jit.GetRegister(static_cast<size_t>(hook.index)) : 0);
    u32 value = memory.Read32(table);
    stats.reads.fetch_add(1, std::memory_order_relaxed);
    const size_t which = hook.svc - ExposureHooks[0].svc;
    stats.table[which].store(table, std::memory_order_relaxed);
    if (stats.value[which].exchange(value, std::memory_order_relaxed) != value) {
        stats.changes[which].fetch_add(1, std::memory_order_relaxed);
    }
    // The last one is kept when the table moves too: the first read of the new table can come before
    // the GPU's result, and any earlier light is closer than none.
    const bool moved = state.table.exchange(table, std::memory_order_relaxed) != table;
    auto& watched = Common::Nx2GpuResults::g_watched[which];
    if (moved) {
        watched.place.store(memory.GetPointerSilent(table), std::memory_order_relaxed);
        Common::Nx2GpuResults::g_any.store(true, std::memory_order_relaxed);
    }
    const u32 results = watched.count.load(std::memory_order_acquire);
    if (state.results.exchange(results, std::memory_order_relaxed) != results &&
        (value & 0x7fffffff) == 0) {
        value = watched.value.load(std::memory_order_relaxed);
        stats.caught.fetch_add(1, std::memory_order_relaxed);
    }
    if ((value & 0x7fffffff) != 0) {
        state.last.store(value, std::memory_order_relaxed);
        state.reused.store(0, std::memory_order_relaxed);
    } else if (const u32 last = state.last.load(std::memory_order_relaxed); last != 0) {
        const u64 missing =
            stats.missing[hook.svc - ExposureHooks[0].svc].fetch_add(1, std::memory_order_relaxed);
        if (missing % 600 == 0) {
            LOG_INFO(Core_ARM, "OoT exposure: measurement {} missing {} times ({} in a row, table {:#x}{})",
                     hook.svc - ExposureHooks[0].svc, missing + 1,
                     state.reused.load(std::memory_order_relaxed) + 1, table, moved ? ", moved" : "");
        }
        if (state.reused.fetch_add(1, std::memory_order_relaxed) >= MaxReuse[which]) {
            state.last.store(0, std::memory_order_relaxed);
        } else if (stats.keep.load(std::memory_order_relaxed)) {
            value = last;
        }
    }
    jit.SetVector(hook.target, {value, 0});
}

} // Anonymous namespace

void Patch(std::span<u8> main_text) {
    PatchExposure(main_text);
    if (Mode() == 0) {
        LOG_INFO(Core_ARM, "OoT native loops: off");
        return;
    }
    const bool verify = Mode() == 2;
    g_search_count = 0;
    for (u32 offset = 32; offset + 64 * 4 < main_text.size(); offset += 4) {
        u32 pair[2];
        std::memcpy(pair, main_text.data() + offset, sizeof(pair));
        if ((pair[0] & 0xffe0fc1f) != 0x0b000008 || (pair[1] & 0xfffffc1f) != 0xa9408009) [[likely]] {
            continue;
        }
        const auto loop = ReadSearch(main_text, offset);
        if (!loop || g_search_count == MaxSearches || (verify && loop->check_word == 0)) {
            continue;
        }
        g_searches[g_search_count++] = *loop;
    }
    for (u32 i = 0; i < g_search_count; ++i) {
        const SearchLoop& loop = g_searches[i];
        PutSvc(main_text, loop.start, FirstSearchSvc + i);
        if (verify) {
            PutSvc(main_text, loop.check, FirstSearchCheckSvc + i);
        }
        LOG_INFO(Core_ARM,
                 "OoT native loops: {} bound at {:#x} to {:#x} (w{} w{} w{}, index x{}, readers x{} "
                 "x{}, type x{}{:+}{:+}, key x{}{:+})",
                 loop.upper ? "upper" : "lower", loop.start, loop.end, loop.low, loop.high,
                 loop.middle, loop.index, loop.reader_a, loop.reader_b, loop.type.base,
                 loop.type.pointer, loop.type.offset, loop.key.base, loop.key.offset);
    }
    bool queued = false;
    if (const auto found = Nx2GuestCode::Find(main_text, QueuedCode, 0)) {
        const auto target = [&](u32 branch) {
            return *Nx2GuestCode::Target(Nx2GuestCode::WordAt(main_text, *found + branch),
                                         *found + branch);
        };
        g_queued_loop = *found;
        g_queued_found = target(QueuedFoundBranch);
        g_queued_none = target(QueuedNoneBranch);
        queued = Nx2GuestCode::WordAt(main_text, g_queued_none) == QueuedNoneWord;
        if (queued) {
            PutSvc(main_text, g_queued_loop, QueuedSvc);
            if (verify) {
                PutSvc(main_text, g_queued_none, QueuedCheckSvc);
            }
        }
    }
    LOG_INFO(Core_ARM, "OoT native loops: {} searches, queued names {} (mode {})", g_search_count,
             queued ? "in place" : "not found", Mode());
}

/// The controller that follows the GPU's time down to 480p: `tbz w8, #0, off` becomes `b off`, its
/// "disabled" path, as the built-in patch for one version of the game does (patch_manager.cpp).
bool PatchResolution(std::span<u8> main_text) {
    constexpr u32 Any = 0;
    constexpr std::array<u32, 11> Code{0x360041e8, 0x7100093f, 0x54000148, 0xbd401662,
                                       0xbd400e63, 0xf001b808, Any,        0xbc697900,
                                       0x1e202048, 0x1e23cc42, 0x1e202840};
    std::optional<u32> found;
    for (u32 offset = 0; offset + Code.size() * 4 <= main_text.size(); offset += 4) {
        if (Nx2GuestCode::WordAt(main_text, offset + 4) != Code[1]) [[likely]] {
            continue;
        }
        bool same = true;
        for (u32 i = 0; same && i < Code.size(); ++i) {
            same = Code[i] == Any || Nx2GuestCode::Fixed(Nx2GuestCode::WordAt(main_text, offset + i * 4)) ==
                                         Nx2GuestCode::Fixed(Code[i]);
        }
        if (same) {
            if (found) {
                LOG_WARNING(Core_ARM, "OoT resolution: found twice, left alone");
                return false;
            }
            found = offset;
        }
    }
    if (!found) {
        LOG_INFO(Core_ARM, "OoT resolution: not found (or patched already)");
        return false;
    }
    const u32 target = *Nx2GuestCode::Target(Nx2GuestCode::WordAt(main_text, *found), 0);
    const u32 branch = 0x14000000 | ((target >> 2) & 0x3ffffff);
    std::memcpy(main_text.data() + *found, &branch, sizeof(branch));
    LOG_INFO(Core_ARM, "OoT resolution: always full ({:#x})", *found);
    return true;
}

bool PatchFrameStep(std::span<u8> main_text) {
    const auto found = Nx2GuestCode::Find(main_text, FrameStepCode, 1);
    if (!found) {
        return false;
    }
    PutSvc(main_text, *found + 4, FrameStepSvc);
    LOG_INFO(Core_ARM, "OoT frame step: in place ({:#x})", *found + 4);
    return true;
}

void Call(u32 svc, Dynarmic::A64::Jit& jit, Memory::Memory& memory,
          [[maybe_unused]] std::size_t core) {
    if (svc == FrameStepSvc) {
        // fdiv s8, s1, s0
        jit.SetVector(8, {Service::Nx2OotTime::g_step.load(std::memory_order_relaxed), 0});
        return;
    }
    if (svc >= ExposureHooks.front().svc && svc <= ExposureHooks.back().svc) {
        LoadMeasurement(ExposureHooks[svc - ExposureHooks.front().svc], jit, memory);
        return;
    }
    const bool verify = Mode() == 2;
    static Pending unused;
    Pending& pending = verify ? PendingOf(jit.GetSP()) : unused;
    const auto reg32 = [&jit](size_t i) { return static_cast<u32>(jit.GetRegister(i)); };
    const auto count_steps = [](u32 steps) {
        g_stats.searches.fetch_add(1, std::memory_order_relaxed);
        g_stats.steps.fetch_add(steps, std::memory_order_relaxed);
        if ((g_stats.searches.load(std::memory_order_relaxed) & 0xff) == 0) {
            Report();
        }
    };
    if (svc >= FirstSearchSvc && svc < FirstSearchSvc + g_search_count) {
        const SearchLoop& loop = g_searches[svc - FirstSearchSvc];
        const u64 module = jit.GetPC() - 4 - loop.start;
        std::atomic<bool>& waiting = loop.upper ? pending.upper : pending.lower;
        if (!(verify && waiting)) {
            Table table;
            Bound bound{.low = reg32(loop.low), .high = reg32(loop.high)};
            u32 steps = 0;
            if (LoadQuery(jit, memory, loop, table) &&
                Search(memory, table, loop.upper, bound, steps) && steps != 0) {
                count_steps(steps);
                if (verify) {
                    waiting = true;
                    (loop.upper ? pending.upper_bound : pending.lower_bound) = bound;
                } else {
                    jit.SetRegister(loop.low, bound.low);
                    jit.SetRegister(loop.high, bound.high);
                    jit.SetRegister(loop.middle, loop.upper ? bound.high : bound.middle);
                    if (loop.upper) {
                        jit.SetRegister(loop.flag, bound.last <= 0 ? 1 : 0);
                    }
                    jit.SetRegister(8, static_cast<u32>(bound.last));
                    jit.SetPC(module + loop.end);
                    return;
                }
            } else if (const u64 left = g_stats.fallback.fetch_add(1, std::memory_order_relaxed);
                       (left & 0xfff) == 0) {
                Reader reader{memory};
                u64 type_at{}, key_at{}, key{}, accessor{};
                u32 type{}, column{};
                const u64 index = jit.GetRegister(loop.index);
                const bool typed = AddressOf(jit, reader, loop.type, type_at) && reader.Read(type_at, type);
                const bool keyed = AddressOf(jit, reader, loop.key, key_at) && reader.Read(key_at, key);
                reader.Read(index + 16, accessor);
                reader.Read(index + 24, column);
                LOG_INFO(Core_ARM,
                         "OoT native: a search left to the guest (loop {}, type {} at {:#x} {}, key {:#x} "
                         "{}, column {}, accessor {:#x}, readers {:#x} {:#x}, {} records, {} steps)",
                         svc - FirstSearchSvc, type, type_at, typed, key, keyed, column, accessor,
                         jit.GetRegister(loop.reader_a), jit.GetRegister(loop.reader_b), table.count,
                         steps);
                Report();
            }
        }
        jit.SetRegister(8, reg32(loop.low) + reg32(loop.high));
        return;
    }
    if (svc >= FirstSearchCheckSvc && svc < FirstSearchCheckSvc + g_search_count) {
        const SearchLoop& loop = g_searches[svc - FirstSearchCheckSvc];
        const u32 low = reg32(loop.low);
        if (!loop.upper) {
            if (pending.lower) {
                pending.lower = false;
                const Bound& bound = pending.lower_bound;
                Check("lower bound", bound.low == low, bound.low, low);
                Check("lower bound order", (bound.last < 0) == (static_cast<s32>(reg32(8)) < 0),
                      static_cast<u32>(bound.last), reg32(8));
            }
            jit.SetRegister(loop.check_word & 31, reg32(8) >> 31);
            return;
        }
        if (pending.upper) {
            pending.upper = false;
            const Bound& bound = pending.upper_bound;
            Check("upper bound", bound.low == low, bound.low, low);
            Check("upper bound flag", (bound.last <= 0) == (reg32(loop.flag) != 0), bound.last <= 0,
                  reg32(loop.flag));
        }
        if ((loop.check_word & 0xffc00000) == 0xb9400000) {
            jit.SetRegister(8, memory.Read32(jit.GetRegister(loop.index)));
            return;
        }
        // cmp low, #0
        jit.SetPstate((low & 0x80000000) | (low == 0 ? 0x40000000 : 0) | 0x20000000);
        return;
    }
    switch (svc) {
    case QueuedSvc: {
        const u64 module = jit.GetPC() - 4 - g_queued_loop;
        if (verify && pending.queued) {
            // The last walk never reached the end of the list: it found the name.
            Check("queued name", pending.queued_found, pending.queued_found, 1);
            pending.queued = false;
        }
        bool known = false;
        u32 walked = 0;
        const bool found = Queued(memory, jit.GetRegister(20), jit.GetRegister(27),
                                  static_cast<s32>(reg32(21)), known, walked);
        if (known) {
            g_stats.queued.fetch_add(1, std::memory_order_relaxed);
            g_stats.queued_names.fetch_add(walked, std::memory_order_relaxed);
            if (!verify) {
                if (!found) {
                    jit.SetRegister(10, walked);
                }
                jit.SetPC(module + (found ? g_queued_found : g_queued_none));
                return;
            }
            pending.queued = true;
            pending.queued_found = found;
        } else {
            g_stats.fallback.fetch_add(1, std::memory_order_relaxed);
        }
        jit.SetRegister(9, jit.GetRegister(27) + 2);
        return;
    }
    case QueuedCheckSvc: {
        if (pending.queued) {
            pending.queued = false;
            // An empty list comes straight here, with the last walk (which found its name) pending.
            if (memory.Read32(jit.GetRegister(20) + 16) != 0) {
                Check("new name", !pending.queued_found, pending.queued_found, 0);
            }
        }
        const u64 at = jit.GetRegister(20) + 8;
        jit.SetRegister(9, memory.Read32(at));
        jit.SetRegister(11, memory.Read32(at + 4));
        return;
    }
    default:
        return;
    }
}

} // namespace Core::Nx2OotNative
