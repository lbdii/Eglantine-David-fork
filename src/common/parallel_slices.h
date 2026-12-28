// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>

namespace Common {

/// Runs task(0) .. task(count - 1), on this thread and on a few helper threads as they wake up.
/// Returns once all are done. The calling thread takes slices too, so it is never slower than
/// alone by more than the wake-up. Nested calls, and calls while another thread uses the helpers,
/// run on the calling thread. EDEN_NX2_PARALLEL_COPY=0: always on the calling thread.
void ParallelSlices(size_t count, const std::function<void(size_t)>& task);

/// task(begin, bytes) over [0, size) in slices of `slice` bytes; one call when it is small.
template <typename Func>
void ParallelBytes(size_t size, Func&& task, size_t slice = 256 * 1024) {
    if (size < slice * 3) {
        task(size_t{0}, size);
        return;
    }
    ParallelSlices((size + slice - 1) / slice, [&](size_t index) {
        const size_t begin = index * slice;
        task(begin, (std::min)(slice, size - begin));
    });
}

} // namespace Common
