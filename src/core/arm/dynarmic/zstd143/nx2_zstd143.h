// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stddef.h>

/* The bytes of the decoder state before its literals buffer. */
#define NX2_ZSTD143_STATE 29144

#ifdef __cplusplus
extern "C" {
#endif
size_t Nx2Zstd143_ContextSize(void);
/* ZSTD_decompressBlock_internal(dctx, dst, capacity, src, size, frame = 1) */
size_t Nx2Zstd143_Block(void* dctx, void* dst, size_t capacity, const void* src, size_t size);
int Nx2Zstd143_IsError(size_t result);
/* The predefined tables: 0 literal lengths, 1 match lengths, 2 offsets. */
const void* Nx2Zstd143_DefaultTable(int which);
#ifdef __cplusplus
}
#endif
