// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

/// v311: reads the ring of the GPU split some fifty entries (one or two draws) ahead of the GPU
/// thread and has the processor bring in what these entries will ask for: the page tables of the
/// constant buffers they bind, then the buffers themselves, and the known index and vertex
/// buffers. The GPU thread waited for each of them in turn, ten thousand times a frame. Only
/// prefetches: whatever it misreads changes nothing but the time.
class RingScout {
public:
    /// Advance() has something to do once the ring is read up to there.
    u64 due{};

    /// What GpuSplit::ExecuteImpl makes of an entry's head word.
    struct Format {
        u64 mask;        ///< Of ring positions
        u64 has_segment; ///< Flag of the entries with one more word
    };
    enum Kind : u64 { Wrap, Engine, Method, Multi, Call, StateMethod, MaxwellMethod, StateBlock };

    /// `available`: end of the entries published, all complete.
    void Advance(const u64* ring, const Format& format, u64 read_position, u64 available,
                 const Tegra::Engines::Maxwell3D& maxwell3d) {
        const Tegra::MemoryManager& memory = maxwell3d.GetMemoryManager();
        const VideoCore::RasterizerInterface& rasterizer = maxwell3d.Rasterizer();
        for (u32 i = 0; i < num_devices; ++i) {
            memory.PrefetchData(devices[i], PrefetchBytes);
        }
        num_devices = 0;
        for (u32 i = 0; i < num_addresses; ++i) {
            const DAddr device = memory.PrefetchPointer(addresses[i]);
            if (device != Tegra::MemoryManager::NoDevice) {
                devices[num_devices++] = device;
            }
        }
        num_addresses = 0;
        for (u32 i = 0; i < num_geometry; ++i) {
            rasterizer.PrefetchGeometry(geometry[i], true);
        }
        num_geometry = 0;

        position = (std::max)(position, read_position);
        const u64 end = (std::min)(available, position + Step);
        while (position < end) {
            const u64 word = ring[position & format.mask];
            switch (static_cast<Kind>(word & 0xf)) {
            case Wrap:
                position = (position | format.mask) + 1;
                break;
            case Engine:
                position += 2;
                break;
            case Multi:
                position += ((word & format.has_segment) != 0 ? 3 : 2) + ((word >> 32) + 1) / 2;
                break;
            case Call:
                position += 2 + ((word >> 8) & 0xffffff);
                break;
            case StateBlock:
                NoteBlock(ring, format, static_cast<u32>((word >> 8) & 0xffff),
                          static_cast<u32>(word >> 32), memory, rasterizer);
                position += 1 + ((word >> 32) + 1) / 2;
                break;
            case Method:
            case StateMethod:
            case MaxwellMethod:
                Note(static_cast<u32>((word >> 8) & 0xffff), static_cast<u32>(word >> 32), memory,
                     rasterizer);
                position += (word & format.has_segment) != 0 ? 2 : 1;
                break;
            default:
                ++position;
                break;
            }
        }
        if (position < available) {
            due = position + Step > Ahead ? position + Step - Ahead : 0;
        } else {
            // Nothing more to read for now: only the steps left, a few entries from here.
            due = num_addresses + num_devices + num_geometry != 0 ? read_position + Step / 4
                                                                  : ~u64{0};
        }
    }

private:
    using Maxwell3D = Tegra::Engines::Maxwell3D;
    using Regs = Maxwell3D::Regs;

    static constexpr u64 Step = 16;
    static constexpr u64 Ahead = 64;
    static constexpr u32 PrefetchBytes = 256;
    static constexpr u32 MaxKept = 24;

    static constexpr u32 CbSize = MAXWELL3D_REG_INDEX(const_buffer.size);
    static constexpr u32 CbData = MAXWELL3D_REG_INDEX(const_buffer.buffer);
    static constexpr u32 BindFirst = MAXWELL3D_REG_INDEX(bind_groups[0].raw_config);
    static constexpr u32 BindStride = MAXWELL3D_REG_INDEX(bind_groups[1].raw_config) - BindFirst;
    static constexpr u32 IndexHigh = MAXWELL3D_REG_INDEX(index_buffer.start_addr_high);
    static constexpr u32 StreamFirst = MAXWELL3D_REG_INDEX(vertex_streams);
    static constexpr u32 StreamStride = sizeof(Regs::VertexStream) / sizeof(u32);
    static_assert(MAXWELL3D_REG_INDEX(const_buffer.address_high) == CbSize + 1 &&
                  MAXWELL3D_REG_INDEX(const_buffer.address_low) == CbSize + 2 &&
                  MAXWELL3D_REG_INDEX(const_buffer.offset) == CbSize + 3 && CbData == CbSize + 4);
    static_assert(MAXWELL3D_REG_INDEX(index_buffer.start_addr_low) == IndexHigh + 1);
    static_assert(offsetof(Regs::VertexStream, address_high) == 4 &&
                  offsetof(Regs::VertexStream, address_low) == 8 && StreamStride == 4);

    void Note(u32 method, u32 value, const Tegra::MemoryManager& memory,
              const VideoCore::RasterizerInterface& rasterizer) {
        if (method - CbSize < CbData + 16 - CbSize) {
            if (method < CbData) {
                const_buffer[method - CbSize] = value;
            } else {
                NoteAddress(ConstBuffer() + const_buffer[3], memory);
            }
        } else if (method - BindFirst < Regs::MaxShaderStage * BindStride) {
            if ((method - BindFirst) % BindStride == 0 && (value & 1) != 0) {
                NoteAddress(ConstBuffer(), memory);
            }
        } else if (method - IndexHigh < 2) {
            index_buffer[method - IndexHigh] = value;
            if (method == IndexHigh + 1) {
                NoteGeometry((GPUVAddr{index_buffer[0]} << 32) | value, rasterizer);
            }
        } else if (method - StreamFirst < Regs::NumVertexArrays * StreamStride) {
            const u32 index = (method - StreamFirst) / StreamStride;
            const u32 word = (method - StreamFirst) % StreamStride;
            if (word == 1) {
                stream_high[index] = value;
            } else if (word == 2 && value != 0) {
                NoteGeometry((GPUVAddr{stream_high[index]} << 32) | value, rasterizer);
            }
        }
    }

    void NoteBlock(const u64* ring, const Format& format, u32 method, u32 count,
                   const Tegra::MemoryManager& memory, const VideoCore::RasterizerInterface& rasterizer) {
        if (count > 64) {
            return;
        }
        for (u32 i = 0; i < count; ++i) {
            const u64 words = ring[(position + 1 + i / 2) & format.mask];
            Note(method + i, static_cast<u32>(words >> (32 * (i & 1))), memory, rasterizer);
        }
    }

    [[nodiscard]] GPUVAddr ConstBuffer() const noexcept {
        return (GPUVAddr{const_buffer[1]} << 32) | const_buffer[2];
    }

    void NoteAddress(GPUVAddr address, const Tegra::MemoryManager& memory) {
        // The stages of a draw bind the same buffer one after the other.
        if ((address >> 6) == last_line || num_addresses == MaxKept) {
            return;
        }
        last_line = address >> 6;
        memory.PrefetchTranslation(address);
        addresses[num_addresses++] = address;
    }

    void NoteGeometry(GPUVAddr address, const VideoCore::RasterizerInterface& rasterizer) {
        if (num_geometry == MaxKept) {
            return;
        }
        rasterizer.PrefetchGeometry(address, false);
        geometry[num_geometry++] = address;
    }

    u64 position{};
    std::array<u32, 4> const_buffer{}; ///< Size, address high and low, offset, as last written
    std::array<u32, 2> index_buffer{};
    std::array<u32, Regs::NumVertexArrays> stream_high{};
    u64 last_line{};
    u32 num_addresses{};
    u32 num_devices{};
    u32 num_geometry{};
    std::array<GPUVAddr, MaxKept> addresses{}; ///< Page table entries on their way
    std::array<DAddr, MaxKept> devices{};      ///< Host page entries on their way
    std::array<GPUVAddr, MaxKept> geometry{};
};

} // namespace VideoCommon
