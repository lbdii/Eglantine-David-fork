// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <QPainter>

#include "common/logging.h"
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "yuzu/home/avatars.h"

namespace Avatars {
namespace {
constexpr u64 ArchiveId = 0x010000000000080AULL;
constexpr size_t Bytes = 256 * 256 * 4;

/// Yaz0, for a file that has to hold exactly `Bytes`; nothing when it is damaged.
std::optional<std::vector<u8>> Unpack(const std::vector<u8>& in) {
    if (in.size() < 17 || std::string_view{reinterpret_cast<const char*>(in.data()), 4} != "Yaz0") {
        return std::nullopt;
    }
    const size_t size = size_t{in[4]} << 24 | size_t{in[5]} << 16 | size_t{in[6]} << 8 | in[7];
    if (size != Bytes) {
        return std::nullopt;
    }
    std::vector<u8> out;
    out.reserve(size);
    size_t at = 16;
    while (out.size() < size) {
        if (at >= in.size()) {
            return std::nullopt;
        }
        const u8 header = in[at++];
        for (int bit = 7; bit >= 0 && out.size() < size; --bit) {
            if ((header >> bit & 1) != 0) {
                if (at >= in.size()) {
                    return std::nullopt;
                }
                out.push_back(in[at++]);
                continue;
            }
            if (at + 1 >= in.size()) {
                return std::nullopt;
            }
            const size_t back = (size_t{in[at] & 0xFu} << 8 | in[at + 1]) + 1;
            size_t length = in[at] >> 4;
            at += 2;
            if (length != 0) {
                length += 2;
            } else if (at < in.size()) {
                length = size_t{in[at++]} + 0x12;
            } else {
                return std::nullopt;
            }
            if (back > out.size() || out.size() + length > size) {
                return std::nullopt;
            }
            for (size_t i = 0; i < length; ++i) {
                out.push_back(out[out.size() - back]);
            }
        }
    }
    return out;
}
} // Anonymous namespace

std::vector<QImage> FromFirmware(Core::System& system) {
    std::vector<QImage> out;
    auto* const contents = system.GetFileSystemController().GetSystemNANDContents();
    const auto nca =
        contents != nullptr ? contents->GetEntry(ArchiveId, FileSys::ContentRecordType::Data)
                            : nullptr;
    const auto packed = nca != nullptr ? nca->GetRomFS() : nullptr;
    const auto files = packed != nullptr ? FileSys::ExtractRomFS(packed) : nullptr;
    const auto folder = files != nullptr ? files->GetSubdirectory("chara") : nullptr;
    if (folder == nullptr) {
        return out;
    }
    // One pale color behind each, as they have none.
    constexpr QRgb Behind[] = {0xffffe3c2, 0xffd3ecff, 0xffdff3c4, 0xffffd6df, 0xffe6dcfa, 0xfffff2b8};
    for (const auto& file : folder->GetFiles()) {
        if (file->GetExtension() != "szs") {
            continue;
        }
        const auto pixels = Unpack(file->ReadAllBytes());
        if (!pixels) {
            continue;
        }
        QImage picture{256, 256, QImage::Format_RGB32};
        picture.fill(Behind[out.size() % std::size(Behind)]);
        QPainter{&picture}.drawImage(0, 0,
                                     QImage{pixels->data(), 256, 256, QImage::Format_RGBA8888});
        out.push_back(std::move(picture));
    }
    LOG_INFO(Frontend, "Pictures of the firmware: {}", out.size());
    return out;
}

} // namespace Avatars
