// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

/// Patches that let a game run at another number of frames a second and keep its speed: the text
/// files the FPSLocker project writes for the console (github.com/masagrator/FPSLocker-Warehouse,
/// FORMAT.md). Each is made for one version of one game, named after its build id. Nothing of them
/// comes with the emulator: the player's choice of a rate fetches those of the game.
namespace Core::FpsPatch {

enum class Type : u8 { S8, S16, S32, S64, U8, U16, U32, U64, F32, F64, Refresh };
enum class Region : u8 { Main, Heap, Alias, Variable };
enum class Compare : u8 { None, Less, LessEqual, Greater, GreaterEqual, Equal, NotEqual };

struct Address {
    Region region{};
    std::vector<s64> offsets; ///< Each but the last leads to a pointer
};

/// Looked at once a frame.
struct Rule {
    Address at;
    Type type{};
    std::vector<std::string> values; ///< Expressions
    Compare compare{};               ///< Only then
    Address compare_at;
    Type compare_type{};
    double compare_value{};
};

struct Write {
    u64 offset; ///< From the start of the program
    std::vector<u8> bytes;
};

/// Where the patch may put what it adds, from the start of the program: code in the free end of
/// the text, variables in a page after the data.
struct Room {
    u64 code;
    u64 code_size;
    u64 data;
    u64 data_size;
};

struct Patch {
    std::vector<Write> writes; ///< Before the game starts
    std::vector<Rule> rules;
};

/// Null with the reason in `error` when it can't be followed to the letter: half a patch would
/// break the game.
[[nodiscard]] std::optional<Patch> Compile(std::string_view text, const Room& room,
                                           std::string& error);

/// One A64 instruction of a patch. `pc`: its place from the start of the program.
struct Symbol {
    std::string name;
    u64 value;
};
[[nodiscard]] std::optional<double> Evaluate(std::string_view expression, double target,
                                             double refresh);

/// The guest's memory, as the rules see it.
struct Memory {
    std::function<bool(u64 address, size_t size)> valid;
    std::function<void(u64 address, void* data, size_t size)> read;
    std::function<void(u64 address, const void* data, size_t size)> write;
    std::array<u64, 4> bases{}; ///< By region: the program, the heap, the alias region, and the program again
    size_t pointer_size{8};
};

/// Follows the rules for `target` frames a second. Returns the rate the patch holds the game to for
/// now (a film in the game), 0 for none.
[[nodiscard]] u32 Apply(const std::vector<Rule>& rules, const Memory& memory, u32 target,
                        u32 refresh);

} // namespace Core::FpsPatch
