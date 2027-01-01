// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>

#include "core/fps_patch.h"

namespace Core::FpsPatch {
namespace {

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void Fail(std::string why) {
    throw Failure{why};
}

// The part of YAML these files use: maps and lists by indentation, lists between brackets that may
// take several lines, quotes, comments.
struct Node {
    enum class Kind : u8 { None, Scalar, List, Map } kind{};
    std::string text;
    std::vector<Node> items;
    std::vector<std::string> keys; ///< Of a map, whose values are `items`

    const Node* Find(std::string_view name) const {
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == name) {
                return &items[i];
            }
        }
        return nullptr;
    }
    void Add(std::string key, Node value) {
        keys.push_back(std::move(key));
        items.push_back(std::move(value));
    }
    const std::string& Text(std::string_view name) const {
        const Node* const node = Find(name);
        if (node == nullptr || node->kind != Kind::Scalar) {
            Fail("no " + std::string{name});
        }
        return node->text;
    }
};

struct Line {
    size_t indent;
    std::string text;
};

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<Line> SplitLines(std::string_view text) {
    std::vector<Line> lines;
    int depth = 0;
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        const int before = depth;
        char quote = 0;
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (quote != 0) {
                quote = c == quote ? '\0' : quote;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')) {
                line = line.substr(0, i);
                break;
            } else if (c == '[') {
                ++depth;
            } else if (c == ']') {
                --depth;
            }
        }
        const auto trimmed = Trim(line);
        if (trimmed.empty() || (before == 0 && trimmed.starts_with("---"))) {
            continue;
        }
        if (before > 0) {
            lines.back().text += ' ';
            lines.back().text += trimmed;
        } else {
            lines.push_back({line.find_first_not_of(" \t"), std::string{trimmed}});
        }
    }
    if (depth != 0) {
        Fail("brackets");
    }
    return lines;
}

Node ParseFlow(std::string_view text, size_t& at) {
    const auto skip = [&] {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
            ++at;
        }
    };
    skip();
    if (at < text.size() && text[at] == '[') {
        Node list{.kind = Node::Kind::List};
        ++at;
        for (;;) {
            skip();
            if (at >= text.size()) {
                Fail("brackets");
            }
            if (text[at] == ']') {
                ++at;
                return list;
            }
            if (text[at] == ',') {
                ++at;
                continue;
            }
            list.items.push_back(ParseFlow(text, at));
        }
    }
    Node scalar{.kind = Node::Kind::Scalar};
    if (at < text.size() && (text[at] == '"' || text[at] == '\'')) {
        const size_t end = text.find(text[at], at + 1);
        if (end == std::string_view::npos) {
            Fail("quotes");
        }
        scalar.text = text.substr(at + 1, end - at - 1);
        at = end + 1;
        return scalar;
    }
    const size_t begin = at;
    while (at < text.size() && text[at] != ',' && text[at] != ']') {
        ++at;
    }
    scalar.text = Trim(text.substr(begin, at - begin));
    return scalar;
}

Node ParseValue(std::string_view text) {
    if (text.starts_with('[') || text.starts_with('"') || text.starts_with('\'')) {
        size_t at = 0;
        return ParseFlow(text, at);
    }
    return {.kind = Node::Kind::Scalar, .text = std::string{text}};
}

Node ParseBlock(std::vector<Line>& lines, size_t& at, size_t indent) {
    Node node;
    const auto is_item = [](const std::string& text) {
        return text == "-" || text.starts_with("- ");
    };
    if (is_item(lines[at].text)) {
        node.kind = Node::Kind::List;
        while (at < lines.size() && lines[at].indent == indent && is_item(lines[at].text)) {
            const std::string rest{Trim(std::string_view{lines[at].text}.substr(1))};
            if (rest.empty()) {
                ++at;
                if (at < lines.size() && lines[at].indent > indent) {
                    node.items.push_back(ParseBlock(lines, at, lines[at].indent));
                }
                continue;
            }
            const size_t colon = rest.find(": ");
            if (rest.front() != '[' && rest.front() != '"' &&
                (colon != std::string::npos || rest.back() == ':')) {
                // A map that starts on the dash's line
                lines[at].indent = indent + (lines[at].text.size() - rest.size());
                lines[at].text = rest;
                node.items.push_back(ParseBlock(lines, at, lines[at].indent));
            } else {
                node.items.push_back(ParseValue(rest));
                ++at;
            }
        }
        return node;
    }
    node.kind = Node::Kind::Map;
    while (at < lines.size() && lines[at].indent == indent && !is_item(lines[at].text)) {
        const std::string& text = lines[at].text;
        const size_t colon = text.find(':');
        if (colon == std::string::npos) {
            Fail("line \"" + text + "\"");
        }
        std::string key{Trim(std::string_view{text}.substr(0, colon))};
        const std::string rest{Trim(std::string_view{text}.substr(colon + 1))};
        ++at;
        if (!rest.empty()) {
            node.Add(std::move(key), ParseValue(rest));
        } else if (at < lines.size() &&
                   (lines[at].indent > indent ||
                    (lines[at].indent == indent && is_item(lines[at].text)))) {
            node.Add(std::move(key), ParseBlock(lines, at, lines[at].indent));
        } else {
            node.Add(std::move(key), Node{});
        }
    }
    return node;
}

Node ParseText(std::string_view text) {
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }
    auto lines = SplitLines(text);
    if (lines.empty()) {
        Fail("empty");
    }
    size_t at = 0;
    Node node = ParseBlock(lines, at, lines.front().indent);
    if (at != lines.size()) {
        Fail("line \"" + lines[at].text + "\"");
    }
    return node;
}

std::optional<s64> Integer(std::string_view text) {
    const bool negative = text.starts_with('-');
    if (negative || text.starts_with('+')) {
        text.remove_prefix(1);
    }
    const bool hex = text.starts_with("0x") || text.starts_with("0X");
    if (hex) {
        text.remove_prefix(2);
    }
    u64 value = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value, hex ? 16 : 10);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return static_cast<s64>(negative ? u64{0} - value : value);
}

s64 NeedInteger(const std::string& text) {
    const auto value = Integer(text);
    if (!value) {
        Fail("number \"" + text + "\"");
    }
    return *value;
}

std::optional<double> Number(const std::string& text) {
    if (const auto value = Integer(text)) {
        return static_cast<double>(*value);
    }
    char* end{};
    const double value = std::strtod(text.c_str(), &end);
    return !text.empty() && *end == '\0' ? std::optional{value} : std::nullopt;
}

Type ReadType(const std::string& text) {
    static const std::map<std::string_view, Type> types{
        {"int8", Type::S8},     {"int16", Type::S16},   {"int32", Type::S32},
        {"int64", Type::S64},   {"uint8", Type::U8},    {"uint16", Type::U16},
        {"uint32", Type::U32},  {"uint64", Type::U64},  {"float", Type::F32},
        {"double", Type::F64},  {"refresh_rate", Type::Refresh}};
    const auto it = types.find(text);
    if (it == types.end()) {
        Fail("type " + text);
    }
    return it->second;
}

size_t SizeOf(Type type) {
    switch (type) {
    case Type::S8:
    case Type::U8:
        return 1;
    case Type::S16:
    case Type::U16:
        return 2;
    case Type::S64:
    case Type::U64:
    case Type::F64:
        return 8;
    default:
        return 4;
    }
}

/// An integer as it is, or a number made one.
std::array<u8, 8> Encode(Type type, std::optional<s64> whole, double number) {
    std::array<u8, 8> bytes{};
    if (type == Type::F32) {
        const float value = static_cast<float>(number);
        std::memcpy(bytes.data(), &value, 4);
    } else if (type == Type::F64) {
        std::memcpy(bytes.data(), &number, 8);
    } else {
        const u64 value = whole          ? static_cast<u64>(*whole)
                          : number < 0.0 ? static_cast<u64>(static_cast<s64>(number))
                                         : static_cast<u64>(number);
        std::memcpy(bytes.data(), &value, SizeOf(type));
    }
    return bytes;
}

void Append(std::vector<u8>& out, Type type, const std::string& text) {
    const auto number = Number(text);
    if (!number || type == Type::Refresh) {
        Fail("value \"" + text + "\"");
    }
    const auto bytes = Encode(type, Integer(text), *number);
    out.insert(out.end(), bytes.begin(), bytes.begin() + static_cast<s64>(SizeOf(type)));
}

std::vector<std::string> Scalars(const Node& node) {
    if (node.kind == Node::Kind::Scalar) {
        return {node.text};
    }
    std::vector<std::string> out;
    for (const Node& item : node.items) {
        if (item.kind != Node::Kind::Scalar) {
            Fail("values");
        }
        out.push_back(item.text);
    }
    if (out.empty()) {
        Fail("values");
    }
    return out;
}

// Instructions.
struct Operand {
    enum class Kind : u8 { X, W, S, D, Q, Number, Label, Text, Memory } kind{};
    u32 index{};    ///< Registers; 31 for sp and the zero registers
    bool stack{};   ///< sp
    s64 value{};
    double number{};
    bool variable{}; ///< `value` is the place of a variable
    bool constant{}; ///< `value` is a whole constant, of which `mov` takes the low half
    bool relative{}; ///< Written with a sign
    std::string text;
    std::vector<Operand> inner;
};

struct Assembler {
    const std::map<std::string, u64>& variables;
    const std::map<std::string, u64>& constants;
    const std::map<std::string, u64>& functions;
    std::map<std::string, u64> labels{};
    u64 pc{};

    Operand Read(const Node& node) const {
        Operand out;
        if (node.kind == Node::Kind::List) {
            out.kind = Operand::Kind::Memory;
            for (const Node& item : node.items) {
                out.inner.push_back(Read(item));
            }
            return out;
        }
        const std::string& t = node.text;
        out.text = t;
        if (t == "sp" || t == "xzr" || t == "wzr" || t == "lr") {
            out.kind = t == "wzr" ? Operand::Kind::W : Operand::Kind::X;
            out.index = t == "lr" ? 30 : 31;
            out.stack = t == "sp";
            return out;
        }
        if (t.size() >= 2 && t.size() <= 3 && std::string_view{"xwsdq"}.find(t[0]) != std::string_view::npos) {
            if (const auto index = Integer(std::string_view{t}.substr(1));
                index && *index >= 0 && *index < 32 && t[1] != '-' && t[1] != '+') {
                out.index = static_cast<u32>(*index);
                out.kind = t[0] == 'x'   ? Operand::Kind::X
                           : t[0] == 'w' ? Operand::Kind::W
                           : t[0] == 's' ? Operand::Kind::S
                           : t[0] == 'd' ? Operand::Kind::D
                                         : Operand::Kind::Q;
                return out;
            }
        }
        if (t.starts_with('$')) {
            out.kind = Operand::Kind::Number;
            if (const auto it = variables.find(t.substr(1)); it != variables.end()) {
                out.value = static_cast<s64>(it->second);
                out.variable = true;
            } else if (const auto other = constants.find(t.substr(1)); other != constants.end()) {
                out.value = static_cast<s64>(other->second);
                out.constant = true;
            } else {
                Fail(t);
            }
            return out;
        }
        if (t.starts_with('_') && t.ends_with("()")) {
            const auto it = functions.find(t.substr(1, t.size() - 3));
            if (it == functions.end()) {
                Fail(t);
            }
            out.kind = Operand::Kind::Number;
            out.value = static_cast<s64>(it->second);
            return out;
        }
        if (t.starts_with(':')) {
            const auto it = labels.find(t);
            if (it == labels.end()) {
                Fail(t);
            }
            out.kind = Operand::Kind::Number;
            out.value = static_cast<s64>(it->second);
            return out;
        }
        if (const auto number = Number(t)) {
            out.kind = Operand::Kind::Number;
            out.number = *number;
            const auto whole = Integer(t);
            out.value = whole.value_or(0);
            out.relative = t.starts_with('+') || t.starts_with('-');
            return out;
        }
        out.kind = Operand::Kind::Text;
        return out;
    }

    u32 One(const Node& line) {
        using K = Operand::Kind;
        if (line.items.empty() || line.items[0].kind != Node::Kind::Scalar) {
            Fail("instruction");
        }
        const std::string& name = line.items[0].text;
        const auto bad = [&]() { Fail("instruction " + name); };
        std::vector<Operand> o;
        for (size_t i = 1; i < line.items.size(); ++i) {
            o.push_back(Read(line.items[i]));
        }
        const auto is = [&](std::initializer_list<K> kinds) {
            return o.size() == kinds.size() &&
                   std::ranges::equal(kinds, o, {}, {}, [](const Operand& one) { return one.kind; });
        };
        const auto need = [&](bool good) {
            if (!good) {
                bad();
            }
        };
        const auto r = [&](size_t i) { return o[i].index; };
        const auto general = [&](size_t i) {
            return o.size() > i && (o[i].kind == K::X || o[i].kind == K::W);
        };
        const auto floating = [&](size_t i) {
            return o.size() > i && (o[i].kind == K::S || o[i].kind == K::D);
        };
        const u32 wide = !o.empty() && o[0].kind == K::X ? 1U << 31 : 0;
        const u32 precise = !o.empty() && o[0].kind == K::D ? 1U << 22 : 0;
        const auto condition = [&](const std::string& text) -> u32 {
            static constexpr std::array<std::string_view, 16> names{
                "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
                "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"};
            if (text == "hs") {
                return 2;
            }
            if (text == "lo") {
                return 3;
            }
            const auto it = std::ranges::find(names, text);
            need(it != names.end());
            return static_cast<u32>(it - names.begin());
        };
        // To a place from the start of the program, or from here when written with a sign.
        const auto distance = [&](const Operand& to, u32 bits) -> u32 {
            need(to.kind == K::Number);
            const s64 bytes = to.relative ? to.value : to.value - static_cast<s64>(pc);
            const s64 words = bytes / 4, half = s64{1} << (bits - 1);
            need(bytes % 4 == 0 && words >= -half && words < half);
            return static_cast<u32>(words) & ((1U << bits) - 1);
        };

        if (name == "nop") {
            return 0xD503201F;
        }
        if (name == "ret") {
            return 0xD65F03C0;
        }
        if (name == "svc") {
            need(is({K::Number}) && o[0].value >= 0 && o[0].value < 65536);
            return 0xD4000001 | static_cast<u32>(o[0].value) << 5;
        }
        if (name == "mrs") {
            need(o.size() == 2 && o[0].kind == K::X && o[1].text == "cntpct_el0");
            return 0xD53BE020 | r(0);
        }
        if (name == "b" || name == "bl") {
            need(o.size() == 1);
            return (name == "b" ? 0x14000000 : 0x94000000) | distance(o[0], 26);
        }
        if (name.starts_with("b.")) {
            need(o.size() == 1);
            return 0x54000000 | distance(o[0], 19) << 5 | condition(name.substr(2));
        }
        if (name == "br" || name == "blr") {
            need(is({K::X}) && !o[0].stack);
            return (name == "br" ? 0xD61F0000 : 0xD63F0000) | r(0) << 5;
        }
        if (name == "cbz" || name == "cbnz") {
            need(general(0) && o.size() == 2);
            return wide | (name == "cbz" ? 0x34000000 : 0x35000000) | distance(o[1], 19) << 5 | r(0);
        }
        if (name == "tbz" || name == "tbnz") {
            need(general(0) && o.size() == 3 && o[1].kind == K::Number && o[1].value >= 0 &&
                 o[1].value < (wide != 0 ? 64 : 32));
            const u32 bit = static_cast<u32>(o[1].value);
            return (bit >> 5) << 31 | (name == "tbz" ? 0x36000000 : 0x37000000) |
                   (bit & 31) << 19 | distance(o[2], 14) << 5 | r(0);
        }
        if (name == "adrp") {
            need(is({K::X, K::Number}));
            const s64 pages = (o[1].value >> 12) - static_cast<s64>(pc >> 12);
            need(pages >= -(s64{1} << 20) && pages < (s64{1} << 20));
            const u32 value = static_cast<u32>(pages) & 0x1FFFFF;
            return 0x90000000 | (value & 3) << 29 | (value >> 2) << 5 | r(0);
        }
        if (name == "mov" || name == "movk" || name == "movz") {
            need(o.size() >= 2 && general(0));
            if (o[1].kind != K::Number) {
                need(o.size() == 2 && o[0].kind == o[1].kind && name == "mov");
                if (o[0].stack || o[1].stack) {
                    return wide | 0x11000000 | r(1) << 5 | r(0); // add, #0
                }
                return wide | 0x2A0003E0 | r(1) << 16 | r(0); // orr
            }
            need(!o[0].stack && o.size() <= 3);
            const s64 shift = o.size() == 3 ? o[2].value : 0;
            need(shift >= 0 && shift % 16 == 0 && shift < (wide != 0 ? 64 : 32));
            u64 value = static_cast<u64>(o[1].value);
            u32 half = static_cast<u32>(shift / 16);
            if (o[1].constant || o[1].variable) { // The part of it the shift speaks of
                value = (value >> shift) & 0xFFFF;
            }
            if (name == "movk" || o.size() == 3) {
                need(value < 65536);
                return wide | (name == "movk" ? 0x72800000 : 0x52800000) | half << 21 |
                       static_cast<u32>(value) << 5 | r(0);
            }
            const u32 halves = wide != 0 ? 4 : 2;
            const u64 mask = wide != 0 ? ~u64{0} : 0xFFFFFFFF;
            value &= mask;
            for (half = 0; half < halves; ++half) {
                if ((value & ~(u64{0xFFFF} << (half * 16))) == 0) {
                    return wide | 0x52800000 | half << 21 |
                           static_cast<u32>(value >> (half * 16)) << 5 | r(0);
                }
            }
            const u64 inverse = ~value & mask;
            for (half = 0; half < halves; ++half) {
                if ((inverse & ~(u64{0xFFFF} << (half * 16))) == 0) {
                    return wide | 0x12800000 | half << 21 |
                           static_cast<u32>(inverse >> (half * 16)) << 5 | r(0);
                }
            }
            bad();
        }
        if (name == "add" || name == "sub" || name == "cmp") {
            if (name == "cmp") { // subs to the zero register
                need(o.size() == 2 && general(0));
                o.insert(o.begin(), Operand{.kind = o[0].kind, .index = 31});
            }
            need(o.size() == 3 && general(0) && o[0].kind == o[1].kind);
            const u32 kind = (name == "add" ? 0U : 1U << 30) | (name == "cmp" ? 1U << 29 : 0U);
            if (o[2].kind != K::Number) {
                need(o[2].kind == o[0].kind && !o[0].stack && !o[1].stack && !o[2].stack);
                return wide | kind | 0x0B000000 | r(2) << 16 | r(1) << 5 | r(0);
            }
            need((name == "cmp" || o[0].stack || r(0) != 31) && (o[1].stack || r(1) != 31));
            u64 value = static_cast<u64>(o[2].value);
            if (o[2].variable) {
                value &= 0xFFF;
            }
            u32 high = 0;
            if (value >= 4096) {
                need((value & 0xFFF) == 0 && value < (u64{1} << 24));
                value >>= 12;
                high = 1U << 22;
            }
            return wide | kind | 0x11000000 | high | static_cast<u32>(value) << 10 | r(1) << 5 | r(0);
        }
        if (name == "lsl") {
            need(o.size() == 3 && general(0) && o[1].kind == o[0].kind && o[2].kind == K::Number);
            const u32 bits = wide != 0 ? 64 : 32;
            need(o[2].value >= 0 && o[2].value < bits);
            const u32 shift = static_cast<u32>(o[2].value);
            return wide | 0x53000000 | (wide != 0 ? 1U << 22 : 0U) | ((bits - shift) % bits) << 16 |
                   (bits - 1 - shift) << 10 | r(1) << 5 | r(0);
        }
        if (name == "mul" || name == "madd") {
            need(o.size() == (name == "mul" ? 3U : 4U) &&
                 std::ranges::all_of(o, [&](const Operand& one) { return one.kind == o[0].kind; }) &&
                 general(0));
            return wide | 0x1B000000 | r(2) << 16 | (name == "mul" ? 31U : r(3)) << 10 | r(1) << 5 |
                   r(0);
        }
        if (name == "sdiv" || name == "udiv") {
            need(o.size() == 3 && general(0) && o[1].kind == o[0].kind && o[2].kind == o[0].kind);
            return wide | 0x1AC00800 | (name == "sdiv" ? 1U << 10 : 0U) | r(2) << 16 | r(1) << 5 | r(0);
        }
        if (name == "csel" || name == "fcsel") {
            need(o.size() == 4 && o[1].kind == o[0].kind && o[2].kind == o[0].kind &&
                 (name == "csel" ? general(0) : floating(0)));
            const u32 when = condition(o[3].text) << 12;
            return (name == "csel" ? wide | 0x1A800000 : precise | 0x1E200C00) | r(2) << 16 | when |
                   r(1) << 5 | r(0);
        }
        if (name == "fadd" || name == "fsub" || name == "fmul" || name == "fdiv" ||
            name == "fminnm" || name == "fmaxnm") {
            need(o.size() == 3 && floating(0) && o[1].kind == o[0].kind && o[2].kind == o[0].kind);
            const u32 kind = name == "fmul"     ? 0U
                             : name == "fdiv"   ? 1U
                             : name == "fadd"   ? 2U
                             : name == "fsub"   ? 3U
                             : name == "fmaxnm" ? 6U
                                                : 7U;
            return precise | 0x1E200800 | r(2) << 16 | kind << 12 | r(1) << 5 | r(0);
        }
        if (name == "fmadd") {
            need(o.size() == 4 && floating(0) &&
                 std::ranges::all_of(o, [&](const Operand& one) { return one.kind == o[0].kind; }));
            return precise | 0x1F000000 | r(2) << 16 | r(3) << 10 | r(1) << 5 | r(0);
        }
        if (name == "fcmp" || name == "fcmpe") {
            need(o.size() == 2 && floating(0));
            const u32 loud = name == "fcmpe" ? 16U : 0U;
            if (o[1].kind == K::Number) {
                need(o[1].number == 0.0);
                return precise | 0x1E202008 | loud | r(0) << 5;
            }
            need(o[1].kind == o[0].kind);
            return precise | 0x1E202000 | loud | r(1) << 16 | r(0) << 5;
        }
        if (name == "fneg" || name == "fsqrt" || name == "fabs") {
            need(o.size() == 2 && floating(0) && o[1].kind == o[0].kind);
            return precise | (name == "fneg" ? 0x1E214000 : name == "fsqrt" ? 0x1E21C000 : 0x1E20C000) |
                   r(1) << 5 | r(0);
        }
        if (name == "fcvt") {
            need(o.size() == 2 && floating(0) && floating(1) && o[0].kind != o[1].kind);
            return (o[0].kind == K::S ? 0x1E624000 : 0x1E22C000) | r(1) << 5 | r(0);
        }
        if (name == "fcvtzu" || name == "fcvtzs") {
            need(o.size() == 2 && general(0) && floating(1));
            return wide | (o[1].kind == K::D ? 1U << 22 : 0U) |
                   (name == "fcvtzu" ? 0x1E390000 : 0x1E380000) | r(1) << 5 | r(0);
        }
        if (name == "ucvtf" || name == "scvtf") {
            need(o.size() == 2 && floating(0));
            if (o[0].kind == o[1].kind) {
                return (name == "ucvtf" ? 0x7E21D800 : 0x5E21D800) | precise | r(1) << 5 | r(0);
            }
            need(general(1));
            return (o[1].kind == K::X ? 1U << 31 : 0U) | precise |
                   (name == "ucvtf" ? 0x1E230000 : 0x1E220000) | r(1) << 5 | r(0);
        }
        if (name == "fmov") {
            need(o.size() == 2);
            if (floating(0) && o[1].kind == o[0].kind) {
                return precise | 0x1E204000 | r(1) << 5 | r(0);
            }
            if (floating(0) && o[1].kind == K::Number) {
                for (u32 code = 0; code < 256; ++code) {
                    const int power = static_cast<int>(((code >> 4) & 7) ^ 4) - 3;
                    const double value = std::ldexp(16 + (code & 15), power - 4);
                    if (((code & 128) != 0 ? -value : value) == o[1].number) {
                        return precise | 0x1E201000 | code << 13 | r(0);
                    }
                }
                bad();
            }
            if (is({K::S, K::W}) || is({K::D, K::X})) {
                return (o[0].kind == K::D ? 0x9E670000 : 0x1E270000) | r(1) << 5 | r(0);
            }
            need(is({K::W, K::S}) || is({K::X, K::D}));
            return (o[0].kind == K::X ? 0x9E660000 : 0x1E260000) | r(1) << 5 | r(0);
        }
        if (name.starts_with("ldr") || name.starts_with("str") || name.starts_with("ldur") ||
            name.starts_with("stur")) {
            const bool load = name[0] == 'l', unscaled = name[2] == 'u';
            const std::string tail = name.substr(unscaled ? 4 : 3);
            need(o.size() >= 2 && o[1].kind == K::Memory && (tail.empty() || tail == "b" || tail == "h"));
            const auto& place = o[1].inner;
            need(!place.empty() && place.size() <= 2 && place[0].kind == K::X &&
                 (place.size() == 1 || place[1].kind == K::Number));
            u32 scale = 0, base = 0;
            switch (o[0].kind) {
            case K::X:
                scale = 3;
                base = 0xF9000000;
                break;
            case K::W:
                scale = tail == "b" ? 0 : tail == "h" ? 1 : 2;
                base = 0x39000000 | scale << 30;
                break;
            case K::S:
                scale = 2;
                base = 0xBD000000;
                break;
            case K::D:
                scale = 3;
                base = 0xFD000000;
                break;
            case K::Q:
                scale = 4;
                base = 0x3D800000;
                break;
            default:
                bad();
            }
            need(tail.empty() || o[0].kind == K::W);
            base |= load ? 1U << 22 : 0U;
            s64 offset = place.size() == 2 ? place[1].value : 0;
            if (place.size() == 2 && place[1].variable) {
                offset &= 0xFFF;
            }
            const u32 registers = place[0].index << 5 | r(0);
            const bool before = o.size() == 3 && o[2].text == "!";
            const bool after = o.size() == 3 && o[2].kind == K::Number && place.size() == 1;
            if (before || after || unscaled) {
                need(o.size() == 2 || !unscaled);
                offset = after ? o[2].value : offset;
                need(offset >= -256 && offset < 256);
                return (base & ~(1U << 24)) | (static_cast<u32>(offset) & 511) << 12 |
                       (before ? 3U : after ? 1U : 0U) << 10 | registers;
            }
            need(o.size() == 2);
            if (offset < 0 || (offset & ((s64{1} << scale) - 1)) != 0) { // ldur, as assemblers do
                need(offset >= -256 && offset < 256);
                return (base & ~(1U << 24)) | (static_cast<u32>(offset) & 511) << 12 | registers;
            }
            need((offset >> scale) < 4096);
            return base | static_cast<u32>(offset >> scale) << 10 | registers;
        }
        if (name == "ldp" || name == "stp") {
            need(o.size() >= 3 && o[1].kind == o[0].kind && o[2].kind == K::Memory);
            const auto& place = o[2].inner;
            need(!place.empty() && place.size() <= 2 && place[0].kind == K::X &&
                 (place.size() == 1 || place[1].kind == K::Number));
            u32 scale = 0, base = 0;
            switch (o[0].kind) {
            case K::X:
                scale = 3;
                base = 0xA8000000;
                break;
            case K::W:
                scale = 2;
                base = 0x28000000;
                break;
            case K::S:
                scale = 2;
                base = 0x2C000000;
                break;
            case K::D:
                scale = 3;
                base = 0x6C000000;
                break;
            case K::Q:
                scale = 4;
                base = 0xAC000000;
                break;
            default:
                bad();
            }
            const bool before = o.size() == 4 && o[3].text == "!";
            const bool after = o.size() == 4 && o[3].kind == K::Number && place.size() == 1;
            need(o.size() == 3 || before || after);
            const s64 offset = after ? o[3].value : place.size() == 2 ? place[1].value : 0;
            const s64 units = offset >> scale;
            need((offset & ((s64{1} << scale) - 1)) == 0 && units >= -64 && units < 64);
            return base | (before ? 3U : after ? 1U : 2U) << 23 | (name == "ldp" ? 1U << 22 : 0U) |
                   (static_cast<u32>(units) & 127) << 15 | r(1) << 10 | place[0].index << 5 | r(0);
        }
        bad();
        return 0;
    }

    /// "[op, …]" and ":label" in turn.
    std::vector<u8> All(const Node& list, u64 start) {
        labels.clear();
        pc = start;
        if (list.kind != Node::Kind::List) {
            Fail("instructions");
        }
        for (const Node& item : list.items) {
            if (item.kind == Node::Kind::List) {
                pc += 4;
            } else if (item.text.starts_with(':')) {
                labels[item.text] = pc;
            } else {
                Fail("instruction " + item.text);
            }
        }
        pc = start;
        std::vector<u8> out;
        for (const Node& item : list.items) {
            if (item.kind == Node::Kind::List) {
                const u32 word = One(item);
                out.insert(out.end(), {static_cast<u8>(word), static_cast<u8>(word >> 8),
                                       static_cast<u8>(word >> 16), static_cast<u8>(word >> 24)});
                pc += 4;
            }
        }
        return out;
    }
};

// Expressions: numbers, the names below, + - * /, parentheses, floor() and TruncDec(value, digits).
struct Expression {
    std::string_view text;
    double target, refresh;
    size_t at{};

    void Skip() {
        while (at < text.size() && text[at] == ' ') {
            ++at;
        }
    }
    bool Take(char c) {
        Skip();
        if (at < text.size() && text[at] == c) {
            ++at;
            return true;
        }
        return false;
    }
    void Need(char c) {
        if (!Take(c)) {
            Fail("expression \"" + std::string{text} + "\"");
        }
    }
    double Sum() {
        double value = Product();
        for (;;) {
            if (Take('+')) {
                value += Product();
            } else if (Take('-')) {
                value -= Product();
            } else {
                return value;
            }
        }
    }
    double Product() {
        double value = Atom();
        for (;;) {
            if (Take('*')) {
                value *= Atom();
            } else if (Take('/')) {
                value /= Atom();
            } else {
                return value;
            }
        }
    }
    double Atom() {
        if (Take('-')) {
            return -Atom();
        }
        if (Take('+')) {
            return Atom();
        }
        if (Take('(')) {
            const double value = Sum();
            Need(')');
            return value;
        }
        Skip();
        const size_t begin = at;
        const auto letter = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        };
        if (at < text.size() && letter(text[at])) {
            while (at < text.size() && letter(text[at])) {
                ++at;
            }
            const auto name = text.substr(begin, at - begin);
            if (name == "FPS_TARGET") {
                return target;
            }
            if (name == "FRAMETIME_TARGET") {
                return 1000.0 / target;
            }
            if (name == "VSYNC_TARGET") {
                return std::max(1.0, std::floor(60.0 / target));
            }
            if (name == "FPS_LOCK_TARGET") {
                return target == refresh ? target + 2.0 : target;
            }
            if (name == "REFRESH_RATE") {
                return refresh;
            }
            if (name == "floor") {
                Need('(');
                const double value = Sum();
                Need(')');
                return std::floor(value);
            }
            if (name == "TruncDec") {
                Need('(');
                const double value = Sum();
                Need(',');
                const double power = std::pow(10.0, Sum());
                Need(')');
                return std::trunc(value * power) / power;
            }
            Fail("name " + std::string{name});
        }
        while (at < text.size() &&
               ((text[at] >= '0' && text[at] <= '9') || text[at] == '.' || text[at] == 'x' ||
                letter(text[at]))) {
            ++at;
        }
        const auto number = Number(std::string{text.substr(begin, at - begin)});
        if (!number) {
            Fail("expression \"" + std::string{text} + "\"");
        }
        return *number;
    }
};

double MustEvaluate(std::string_view expression, double target, double refresh) {
    Expression one{expression, target, refresh};
    const double value = one.Sum();
    one.Skip();
    if (one.at != expression.size()) {
        Fail("expression \"" + std::string{expression} + "\"");
    }
    return value;
}

Address ReadAddress(const Node* node, const std::map<std::string, u64>& variables) {
    if (node == nullptr || node->kind != Node::Kind::List || node->items.empty()) {
        Fail("address");
    }
    Address out;
    const std::string& region = node->items[0].text;
    size_t i = 1;
    if (region == "VARIABLE") {
        const auto it = node->items.size() == 2 ? variables.find(node->items[1].text)
                                                : variables.end();
        if (it == variables.end()) {
            Fail("variable");
        }
        out.region = Region::Variable;
        out.offsets.push_back(static_cast<s64>(it->second));
        return out;
    }
    if (region == "MAIN") {
        out.region = Region::Main;
    } else if (region == "HEAP") {
        out.region = Region::Heap;
    } else if (region == "ALIAS") {
        out.region = Region::Alias;
    } else {
        Fail("region " + region);
    }
    for (; i < node->items.size(); ++i) {
        out.offsets.push_back(NeedInteger(node->items[i].text));
    }
    return out;
}

Patch CompileOrThrow(std::string_view text, const Room& room) {
    const Node root = ParseText(text);
    Patch patch;
    std::map<std::string, u64> variables, constants, functions;
    u64 data = room.data, code = room.code;

    const auto entries = [&root](std::string_view name) -> const std::vector<Node>& {
        static const std::vector<Node> none;
        const Node* const node = root.Find(name);
        return node != nullptr ? node->items : none;
    };
    const auto& declarations = entries("DECLARATIONS");
    for (const Node& one : declarations) {
        const std::string& kind = one.Text("type");
        if (kind == "const") {
            constants[one.Text("name")] = static_cast<u64>(NeedInteger(one.Text("value")));
        } else if (kind == "variable") {
            const Type type = ReadType(one.Text("value_type"));
            std::vector<u8> bytes;
            const Node* const start = one.Find("default_value");
            for (const auto& value : start != nullptr ? Scalars(*start) : std::vector<std::string>{"0"}) {
                Append(bytes, type, value);
            }
            const u64 size = SizeOf(type);
            data = (data + size - 1) / size * size;
            if (data + bytes.size() > room.data + room.data_size) {
                Fail("too many variables");
            }
            variables[one.Text("name")] = data;
            if (const Node* const formula = one.Find("evaluate")) {
                patch.rules.push_back({.at = {Region::Variable, {static_cast<s64>(data)}},
                                       .type = type,
                                       .values = Scalars(*formula)});
            }
            patch.writes.push_back({data, std::move(bytes)});
            data += patch.writes.back().bytes.size();
        } else if (kind != "code") {
            Fail("declaration " + kind);
        }
    }
    const auto place_code = [&](std::vector<u8> bytes) {
        const u64 at = code;
        code += bytes.size();
        if (code > room.code + room.code_size) {
            Fail("no room for its code");
        }
        patch.writes.push_back({at, std::move(bytes)});
        return at;
    };
    const auto words = [](std::initializer_list<u32> list) {
        std::vector<u8> out(list.size() * 4);
        std::memcpy(out.data(), list.begin(), out.size());
        return out;
    };
    // The two functions FPSLocker lends: only when called.
    if (text.find("_convertTickToTimeSpan()") != std::string_view::npos) {
        // x0 = x0 * 625 / 12 (19.2 MHz to nanoseconds)
        functions["convertTickToTimeSpan"] =
            place_code(words({0xD2804E21, 0x9B017C00, 0xD2800181, 0x9AC10800, 0xD65F03C0}));
    }
    if (text.find("_setUserInactivityDetectionTimeExtended()") != std::string_view::npos) {
        functions["setUserInactivityDetectionTimeExtended"] = place_code(words({0xD65F03C0}));
    }
    Assembler assembler{variables, constants, functions};
    const auto instructions = [](const Node& one) -> const Node& {
        const Node* const list = one.Find("instructions");
        if (list == nullptr) {
            Fail("no instructions");
        }
        return *list;
    };
    for (const Node& one : declarations) {
        if (one.Text("type") == "code") {
            // (One may call itself.)
            functions[one.Text("name")] = code;
            functions[one.Text("name")] = place_code(assembler.All(instructions(one), code));
        }
    }
    for (const Node& one : entries("MASTER_WRITE")) {
        const std::string& kind = one.Text("type");
        const u64 offset = static_cast<u64>(NeedInteger(one.Text("main_offset")));
        if (kind == "bytes") {
            const Type type = ReadType(one.Text("value_type"));
            std::vector<u8> bytes;
            const Node* const values = one.Find("value");
            for (const auto& value : Scalars(values != nullptr ? *values : Node{})) {
                Append(bytes, type, value);
            }
            patch.writes.push_back({offset, std::move(bytes)});
        } else if (kind == "asm_a64") {
            patch.writes.push_back({offset, assembler.All(instructions(one), offset)});
        } else {
            Fail(kind);
        }
    }
    for (const Node& one : entries("ALL_FPS")) {
        const std::string& kind = one.Text("type");
        if (kind == "block") {
            continue; // FPSLocker's own delay, which isn't here
        }
        const auto type_of = [&](std::string_view field, std::string_view address) {
            if (const Node* const type = one.Find(field)) {
                return ReadType(type->text);
            }
            const Node* const place = one.Find(address); // A variable has its own
            if (place != nullptr && place->items.size() == 2 && place->items[0].text == "VARIABLE") {
                for (const Node& declared : declarations) {
                    if (declared.Text("type") == "variable" &&
                        declared.Text("name") == place->items[1].text) {
                        return ReadType(declared.Text("value_type"));
                    }
                }
            }
            Fail("no " + std::string{field});
        };
        Rule rule{.type = type_of("value_type", "address")};
        if (kind != "write" && kind != "evaluate_write" && kind != "compare" &&
            kind != "evaluate_compare") {
            Fail(kind);
        }
        if (rule.type != Type::Refresh) {
            rule.at = ReadAddress(one.Find("address"), variables);
            if (rule.at.offsets.empty()) {
                Fail("address");
            }
        }
        const Node* const values = one.Find("value");
        rule.values = Scalars(values != nullptr ? *values : Node{});
        if (kind == "compare" || kind == "evaluate_compare") {
            static const std::map<std::string_view, Compare> compares{
                {"<", Compare::Less},     {"<=", Compare::LessEqual},
                {">", Compare::Greater},  {">=", Compare::GreaterEqual},
                {"==", Compare::Equal},   {"!=", Compare::NotEqual}};
            const auto it = compares.find(one.Text("compare_type"));
            if (it == compares.end()) {
                Fail("comparison");
            }
            rule.compare = it->second;
            rule.compare_at = ReadAddress(one.Find("compare_address"), variables);
            rule.compare_type = type_of("compare_value_type", "compare_address");
            const auto value = Number(one.Text("compare_value"));
            if (!value || rule.compare_at.offsets.empty() || rule.compare_type == Type::Refresh) {
                Fail("comparison");
            }
            rule.compare_value = *value;
        }
        patch.rules.push_back(std::move(rule));
    }
    for (const Rule& rule : patch.rules) { // All of them can be worked out
        for (const auto& value : rule.values) {
            (void)MustEvaluate(value, 60.0, 60.0);
        }
    }
    return patch;
}

std::optional<u64> Locate(const Address& address, const Memory& memory) {
    u64 at = memory.bases[static_cast<size_t>(address.region)];
    for (size_t i = 0; i < address.offsets.size(); ++i) {
        at += static_cast<u64>(address.offsets[i]);
        if (i + 1 < address.offsets.size()) {
            if (!memory.valid(at, memory.pointer_size)) {
                return std::nullopt;
            }
            u64 pointer = 0;
            memory.read(at, &pointer, memory.pointer_size);
            if (pointer == 0) {
                return std::nullopt;
            }
            at = pointer;
        }
    }
    return at;
}

double Decode(Type type, const std::array<u8, 8>& bytes) {
    const auto as = [&bytes]<typename T>(T value) {
        std::memcpy(&value, bytes.data(), sizeof(T));
        return static_cast<double>(value);
    };
    switch (type) {
    case Type::S8:
        return as(s8{});
    case Type::S16:
        return as(s16{});
    case Type::S32:
        return as(s32{});
    case Type::S64:
        return as(s64{});
    case Type::U8:
        return as(u8{});
    case Type::U16:
        return as(u16{});
    case Type::U64:
        return as(u64{});
    case Type::F32:
        return as(float{});
    case Type::F64:
        return as(double{});
    default:
        return as(u32{});
    }
}

} // Anonymous namespace

std::optional<Patch> Compile(std::string_view text, const Room& room, std::string& error) {
    try {
        return CompileOrThrow(text, room);
    } catch (const Failure& failure) {
        error = failure.what();
        return std::nullopt;
    }
}

std::optional<double> Evaluate(std::string_view expression, double target, double refresh) {
    try {
        return MustEvaluate(expression, target, refresh);
    } catch (const Failure&) {
        return std::nullopt;
    }
}

u32 Apply(const std::vector<Rule>& rules, const Memory& memory, u32 target, u32 refresh) {
    u32 held = 0;
    for (const Rule& rule : rules) {
        if (rule.compare != Compare::None) {
            const auto at = Locate(rule.compare_at, memory);
            const size_t size = SizeOf(rule.compare_type);
            if (!at || !memory.valid(*at, size)) {
                continue;
            }
            std::array<u8, 8> bytes{};
            memory.read(*at, bytes.data(), size);
            const double value = Decode(rule.compare_type, bytes);
            const bool holds = rule.compare == Compare::Less           ? value < rule.compare_value
                               : rule.compare == Compare::LessEqual    ? value <= rule.compare_value
                               : rule.compare == Compare::Greater      ? value > rule.compare_value
                               : rule.compare == Compare::GreaterEqual ? value >= rule.compare_value
                               : rule.compare == Compare::Equal        ? value == rule.compare_value
                                                                       : value != rule.compare_value;
            if (!holds) {
                continue;
            }
        }
        if (rule.type == Type::Refresh) {
            held = static_cast<u32>(
                Evaluate(rule.values.front(), target, refresh).value_or(0.0));
            continue;
        }
        const auto at = Locate(rule.at, memory);
        const size_t size = SizeOf(rule.type);
        if (!at || !memory.valid(*at, size * rule.values.size())) {
            continue;
        }
        for (size_t i = 0; i < rule.values.size(); ++i) {
            const auto bytes = Encode(rule.type, Integer(rule.values[i]),
                                      Evaluate(rule.values[i], target, refresh).value_or(0.0));
            std::array<u8, 8> now{};
            memory.read(*at + i * size, now.data(), size);
            if (std::memcmp(now.data(), bytes.data(), size) != 0) {
                memory.write(*at + i * size, bytes.data(), size);
            }
        }
    }
    return held;
}

} // namespace Core::FpsPatch
