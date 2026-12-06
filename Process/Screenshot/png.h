/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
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

/*
 * png.h -- a PNG writer for 32-bit XRGB pixels.
 *
 * 8-bit RGB (colour type 2), each row filtered with whichever of the five
 * PNG filters leaves the smallest residue, then deflated: LZ77 over a
 * 32 KiB window (hash chains) coded with the fixed Huffman tables, in one
 * zlib stream, one IDAT chunk. Screen contents (flat areas, repeated
 * widgets) compress well with that; nothing here needs more than malloc.
 */

#ifndef __XE_PNG_H__
#define __XE_PNG_H__

#include <stdint.h>
#include <stddef.h>

/*
 * XePngEncode -- encode a rectangle of 0x??RRGGBB pixels as a PNG file
 * @param px -- the first pixel of the rectangle
 * @param stride -- pixels from one row to the next
 * @param w, h -- size of the rectangle
 * @param out -- receives a malloc'd buffer with the file
 * @param outLen -- receives its length
 * @return 0, or -1 when out of memory
 */
int XePngEncode(const uint32_t* px, int stride, int w, int h, uint8_t** out, size_t* outLen);

#endif
