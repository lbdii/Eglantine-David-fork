// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/assert.h"

namespace VideoCommon::Detail {
template <typename... Args>
[[gnu::noinline, gnu::cold]] void AssertFailed(const char* file, unsigned int line,
                                               const char* function,
                                               fmt::format_string<Args...> format, Args... args) {
    ::Common::Log::FmtLogMessage(::Common::Log::Class::Debug, ::Common::Log::Level::Critical, file,
                                 line, function, format, args...);
    AssertFailSoftImpl();
}
} // namespace VideoCommon::Detail

// v314: common/assert.h calls a function that is never inlined for every check, and hands it the
// locals of the condition by reference, which keeps them in memory all along the caller. Here the
// check is a branch and only a failure calls something, with copies of what the message prints.
#undef ASSERT_MSG
#define ASSERT_MSG(_a_, ...)                                                                       \
    (__builtin_expect(static_cast<bool>(_a_), true)                                                \
         ? static_cast<void>(0)                                                                    \
         : ::VideoCommon::Detail::AssertFailed(__FILE__, __LINE__, __func__,                       \
                                               ": assert " __VA_ARGS__))
