// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <string>
#include <vector>

#include "common/assert.h"
#include "core/file_sys/system_archive/mii_model.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace FileSys::SystemArchive {

namespace {

// What a game gets for the Mii characters when no firmware can be read: files as its library
// expects them, where every shape is a triangle without a surface and every texture is clear.
// Those of 16 bytes that were here before had the library take whatever followed them for sizes,
// and New Super Mario Bros. U Deluxe stopped on its title screen; it also stops when a face or a
// nose is said to be missing, which no real file does.

/// Tables at the start of a file: the magic, the version, then for each kind of part its largest
/// size and its alignment, then the parts of all kinds one after the other.
struct Layout {
    const char* magic;
    u32 kinds;
    u32 parts;
    u32 part_size;
    u32 data; ///< Where the one part's data is, that all share.
};
constexpr Layout SHAPES{"NFSR", 12, 4 + 12 * 2 + 132 * 6 + 1 + 18 * 2, 0x58, 0x16000};
constexpr Layout TEXTURES{"NFTR", 11, 327, 0x1C, 0x2800};

constexpr u32 LARGEST_PART = 0x1000;    ///< And its alignment.
constexpr u32 ATTRIBUTE_BYTES = 0x40;   ///< Three vertices of any format.
constexpr u32 ATTRIBUTES = 5;           ///< Positions, normals, coordinates, tangents, parameters.
constexpr u32 INDEX_BYTES = 6;          ///< One triangle.
constexpr u16 TEXTURE_EDGE = 8;
constexpr u8 FORMAT_RGBA8 = 2;
constexpr u32 TEXTURE_BYTES = TEXTURE_EDGE * TEXTURE_EDGE * 4;

/// `size` zeros as a zlib stream: one block that is not compressed.
std::vector<u8> ZlibZeros(u16 size) {
    std::vector<u8> out(2 + 5 + size + 4);
    out[0] = 0x78;
    out[1] = 0x01;
    out[2] = 0x01; // The last block, stored.
    out[3] = static_cast<u8>(size);
    out[4] = static_cast<u8>(size >> 8);
    out[5] = static_cast<u8>(~size);
    out[6] = static_cast<u8>(~size >> 8);
    // Adler-32 of zeros: the count, then 1.
    out[size + 7] = static_cast<u8>(size >> 8);
    out[size + 8] = static_cast<u8>(size);
    out[size + 10] = 1;
    return out;
}

template <typename Describe>
VirtualFile MakeResource(const Layout& layout, u16 data_size, std::string name,
                         Describe&& describe) {
    const std::vector<u8> packed = ZlibZeros(data_size);
    std::vector<u8> file(layout.data + packed.size());
    const auto put = [&file](size_t at, auto value) {
        std::memcpy(file.data() + at, &value, sizeof(value));
    };
    std::memcpy(file.data(), layout.magic, 4);
    put(4, u32{1});
    for (u32 word = 0; word < layout.kinds * 2; ++word) {
        put(0xC + word * 4, LARGEST_PART);
    }
    const u32 first = 0xC + layout.kinds * 8;
    ASSERT(first + layout.parts * layout.part_size <= layout.data);
    for (u32 part = 0; part < layout.parts; ++part) {
        const size_t at = first + size_t{part} * layout.part_size;
        put(at, layout.data);
        put(at + 4, u32{data_size});
        put(at + 8, static_cast<u32>(packed.size()));
        describe(put, at + 0x10);
    }
    std::memcpy(file.data() + layout.data, packed.data(), packed.size());
    return std::make_shared<VectorVfsFile>(std::move(file), std::move(name));
}

VirtualFile ClearTextures(std::string name) {
    return MakeResource(TEXTURES, TEXTURE_BYTES, std::move(name), [](auto&& put, size_t at) {
        put(at + 4, TEXTURE_EDGE);
        put(at + 6, TEXTURE_EDGE);
        put(at + 8, FORMAT_RGBA8);
        put(at + 9, u8{1}); // Levels.
    });
}

VirtualFile FlatShapes(std::string name) {
    constexpr u16 size = ATTRIBUTE_BYTES * ATTRIBUTES + INDEX_BYTES;
    return MakeResource(SHAPES, size, std::move(name), [](auto&& put, size_t at) {
        for (u32 i = 0; i < ATTRIBUTES; ++i) {
            put(at + i * 4, i * ATTRIBUTE_BYTES);
            put(at + 0x14 + i * 4, ATTRIBUTE_BYTES);
        }
        put(at + 0x28, ATTRIBUTES * ATTRIBUTE_BYTES);
        put(at + 0x2C, INDEX_BYTES);
        // The box around it, not empty for whoever divides by its size.
        for (u32 i = 0; i < 3; ++i) {
            put(at + 0x30 + i * 4, -1.0f);
            put(at + 0x3C + i * 4, 1.0f);
        }
    });
}

} // Anonymous namespace

VirtualDir MiiModel() {
    return std::make_shared<VectorVfsDirectory>(
        std::vector<VirtualFile>{
            ClearTextures("NXTextureLowLinear.dat"),
            ClearTextures("NXTextureLowSRGB.dat"),
            ClearTextures("NXTextureMidLinear.dat"),
            ClearTextures("NXTextureMidSRGB.dat"),
            FlatShapes("ShapeHigh.dat"),
            FlatShapes("ShapeMid.dat"),
        },
        std::vector<VirtualDir>{}, "data");
}

} // namespace FileSys::SystemArchive
