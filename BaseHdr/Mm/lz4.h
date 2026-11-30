/**
* @file lz4.h
*
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

#ifndef __AU_LZ4_H__
#define __AU_LZ4_H__

/*
 * LZ4 *block* format decompressor (not the frame format): the codec the
 * weight store uses for compressed chunks. Written from the format
 * description (lz4_Block_format.md); every read and write is bounds
 * checked, so a corrupt or hostile block fails instead of overrunning.
 *
 * Pure C with no kernel dependencies: Tools/wstore builds the same file on
 * the host to verify every chunk it writes.
 */

#include <stdint.h>

#define AU_LZ4_ERR_INPUT   -1   /* truncated input, or bad length encoding */
#define AU_LZ4_ERR_OUTPUT  -2   /* output would not fit in dst_cap */
#define AU_LZ4_ERR_OFFSET  -3   /* match offset 0 or before the output start */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief AuLZ4DecompressBlock -- decompress one LZ4 block
 * @param src -- compressed block
 * @param src_len -- exact size of the block
 * @param dst -- output buffer
 * @param dst_cap -- capacity of dst
 * @return bytes written to dst, or a negative AU_LZ4_ERR_*
 */
int64_t AuLZ4DecompressBlock(const uint8_t* src, uint64_t src_len, uint8_t* dst, uint64_t dst_cap);

#ifdef __cplusplus
}
#endif

#endif
