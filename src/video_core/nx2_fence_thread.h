// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace VideoCommon {
/// Set on the fence manager's release thread: the only one that pops downloads, so it may hand
/// the buffer cache lock over between copies (BufferCache::PopAsyncBuffers).
inline thread_local bool g_on_fence_release_thread = false;
} // namespace VideoCommon
