#ifndef LZ4C_H
#define LZ4C_H
#include <stddef.h>
#include <stdint.h>

/* compress n bytes of src into one LZ4 block; returns the block size, or 0
 * if it does not fit in cap (n + n / 255 + 16 is always enough) */
size_t lz4_compress_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap);

#endif
