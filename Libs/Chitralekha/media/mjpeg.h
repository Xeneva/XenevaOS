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

#ifndef __CHITRALEKHA_MJPEG_H__
#define __CHITRALEKHA_MJPEG_H__

#include <_xeneva.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
XE_EXTERN {
#endif

/*
 * Motion JPEG frames (USB cameras) and baseline JPEG images.
 *
 * Huffman coded sequential JPEG, 8 bit, grey or Y'CbCr with any chroma
 * subsampling (4:4:4, 4:2:2, 4:2:0, ...), restart intervals. Camera
 * frames usually leave the Huffman tables out (an MJPEG stream relies on
 * the standard ones, ITU T.81 annex K.3): they are filled in. Progressive
 * and arithmetic coded JPEG are not decoded.
 *
 * Decoding needs no heap: the state lives on the caller's stack. Output
 * is 32 bit 0xAARRGGBB with alpha 0xFF, the pixel format of a ChCanvas.
 */

#define CH_JPEG_OK		   0
#define CH_JPEG_EINVAL	   (-1) /* not a JPEG this decoder handles */
#define CH_JPEG_ETRUNCATED (-2) /* data ended early: the image is partly decoded */

/*
 * ChJpegInfo -- image size of a JPEG frame
 * @return CH_JPEG_OK, or CH_JPEG_EINVAL
 */
XE_EXPORT int ChJpegInfo(const uint8_t* data, size_t len, int* width, int* height);

/*
 * ChJpegDecode -- decode a JPEG frame into pixels
 * @param dst -- top left output pixel
 * @param dst_stride -- pixels per output row
 * @param dst_w, dst_h -- output area: what falls outside is not written
 * @param scale -- 0 full size, 1 half, 2 quarter, 3 eighth (each output
 *                 pixel is one image pixel, no filtering)
 * @return CH_JPEG_OK, CH_JPEG_EINVAL, or CH_JPEG_ETRUNCATED (what was
 *         decoded is in dst)
 */
XE_EXPORT int ChJpegDecode(const uint8_t* data, size_t len, uint32_t* dst, int dst_stride,
						   int dst_w, int dst_h, int scale);

/*
 * ChYUYVToXRGB -- packed 4:2:2 Y'CbCr (Y0 Cb Y1 Cr, uncompressed USB video)
 * into pixels
 * @param src_stride -- bytes per source row
 * @param scale -- as for ChJpegDecode
 */
XE_EXPORT void ChYUYVToXRGB(const uint8_t* src, int width, int height, int src_stride,
							uint32_t* dst, int dst_stride, int dst_w, int dst_h, int scale);

#ifdef __cplusplus
}
#endif

#endif
