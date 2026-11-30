/*
 * xeqr.h -- a small QR code encoder (byte mode, versions 1-10, ECC L or M).
 *
 * Enough for a URL or a Wi-Fi string on a screen: up to 213 bytes at ECC M.
 * No allocation, no dependencies; the module grid goes into a caller buffer.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */
#ifndef __XEQR_H__
#define __XEQR_H__

#include <stdint.h>

#define XEQR_MAX_VERSION 10
#define XEQR_MAX_SIZE    (XEQR_MAX_VERSION * 4 + 17)   /* 57 modules per side */

#define XEQR_ECC_L 0
#define XEQR_ECC_M 1

#ifdef __cplusplus
extern "C" {
#endif

/* Encode len bytes of data with the smallest version that holds them.
 * modules gets size*size bytes, row by row, 1 = dark; it must hold
 * XEQR_MAX_SIZE * XEQR_MAX_SIZE bytes. Returns the size (21..57), or -1 if
 * the data does not fit in version 10. Leave a 4-module light border
 * around the grid when drawing it. */
int xeqr_encode(const uint8_t* data, int len, int ecc, uint8_t* modules);

#ifdef __cplusplus
}
#endif

#endif
