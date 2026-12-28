/* zstd 1.4.3's block decoder (BSD license, see LICENSE), the version inside Ocarina of Time: its
 * decoder state has the same layout, so one block can be decoded natively and the game goes on with
 * the next. Its names are renamed: the emulator links a newer zstd as well. */
#define ZSTD_NX2_RENAMED 1
#include "nx2_rename.h"
#include <string.h>
#include <stddef.h>
#include "error_private.inc"
#include "entropy_common.inc"
#include "fse_decompress.inc"
#include "huf_decompress.inc"
#include "zstd_decompress_block.inc"
#include "nx2_zstd143.h"

void ZSTD_checkContinuity(ZSTD_DCtx* dctx, const void* dst) { (void)dctx; (void)dst; }

#define CHECK(field, offset) _Static_assert(offsetof(ZSTD_DCtx, field) == (offset), #field)
CHECK(LLTptr, 0);
CHECK(MLTptr, 8);
CHECK(OFTptr, 16);
CHECK(HUFptr, 24);
CHECK(entropy.LLTable, 32);
CHECK(entropy.OFTable, 4136);
CHECK(entropy.MLTable, 6192);
CHECK(entropy.hufTable, 10296);
CHECK(entropy.rep, 26684);
CHECK(previousDstEnd, 28744);
CHECK(prefixStart, 28752);
CHECK(virtualStart, 28760);
CHECK(dictEnd, 28768);
CHECK(litPtr, 28952);
CHECK(litSize, 28984);
CHECK(bmi2, 29008);
CHECK(litBuffer, NX2_ZSTD143_STATE);

size_t Nx2Zstd143_ContextSize(void) { return sizeof(ZSTD_DCtx); }

size_t Nx2Zstd143_Block(void* dctx, void* dst, size_t capacity, const void* src, size_t size) {
    return ZSTD_decompressBlock_internal((ZSTD_DCtx*)dctx, dst, capacity, src, size, 1);
}

int Nx2Zstd143_IsError(size_t result) { return ERR_isError(result) != 0; }

const void* Nx2Zstd143_DefaultTable(int which) {
    return which == 0 ? (const void*)LL_defaultDTable
                      : which == 1 ? (const void*)ML_defaultDTable : (const void*)OF_defaultDTable;
}
