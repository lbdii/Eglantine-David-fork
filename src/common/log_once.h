// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/logging.h"

/// For what thousands of shaders do each: said once, the log stays readable and small.
#define LOG_WARNING_ONCE(log_class, ...)                                                           \
    do {                                                                                           \
        static std::atomic_flag said_ = ATOMIC_FLAG_INIT;                                          \
        if (!said_.test_and_set(std::memory_order_relaxed)) {                                      \
            LOG_WARNING(log_class, __VA_ARGS__);                                                   \
        }                                                                                          \
    } while (false)
