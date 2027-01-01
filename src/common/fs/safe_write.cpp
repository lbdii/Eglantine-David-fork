// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <system_error>

#include "common/fs/path_util.h"
#include "common/fs/safe_write.h"
#include "common/logging.h"

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Common::FS {
namespace {
std::FILE* OpenRaw(const std::filesystem::path& path, bool write) {
#ifdef _WIN32
    return _wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

std::filesystem::path With(const std::filesystem::path& path, const char* end) {
    std::filesystem::path other = path;
    other += end;
    return other;
}

bool Take(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    return !ec;
#endif
}
} // Anonymous namespace

bool IsSoundText(const std::filesystem::path& path) {
    std::FILE* const file = OpenRaw(path, false);
    if (file == nullptr) {
        return false;
    }
    std::array<char, 4096> part;
    bool sound = true, any = false;
    for (size_t size; sound && (size = std::fread(part.data(), 1, part.size(), file)) != 0;) {
        any = true;
        sound = std::find(part.begin(), part.begin() + size, '\0') == part.begin() + size;
    }
    std::fclose(file);
    return any && sound;
}

void RestoreIfLost(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        // Taken away on purpose, unless the next one was about to take its place.
        if (const auto fresh = With(path, ".new"); IsSoundText(fresh)) {
            Take(fresh, path);
        }
        return;
    }
    const auto copy = With(path, ".bak");
    if (IsSoundText(path) || !IsSoundText(copy)) {
        return;
    }
    Take(path, With(path, ".lost")); // For whoever wants to look
    std::filesystem::copy_file(copy, path, std::filesystem::copy_options::overwrite_existing, ec);
    LOG_WARNING(Common_Filesystem, "{} was lost (a power cut?): the copy of before is {}",
                PathToUTF8String(path.filename()), ec ? "not readable" : "back");
}

bool ReplaceSafely(const std::filesystem::path& path,
                   const std::function<bool(std::FILE*)>& write) {
    const auto fresh = With(path, ".new");
    std::FILE* const file = OpenRaw(fresh, true);
    if (file == nullptr) {
        return false;
    }
    bool good = write(file) && std::fflush(file) == 0;
#ifdef _WIN32
    good = good && _commit(_fileno(file)) == 0;
#else
    good = good && fsync(fileno(file)) == 0;
#endif
    good = std::fclose(file) == 0 && good;
    std::error_code ec;
    if (!good) {
        std::filesystem::remove(fresh, ec);
        return false;
    }
    if (IsSoundText(path)) {
        Take(path, With(path, ".bak"));
    }
    return Take(fresh, path);
}

} // namespace Common::FS
