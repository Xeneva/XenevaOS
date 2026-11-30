/* Xeneva freestanding C++ shim for HarfBuzz: XEClib's stdint.h ends with
 * "#define bool char" (for C); in C++ that turns every bool into char */
#pragma once
#include_next <stdint.h>
#ifdef __cplusplus
#undef bool
#endif
