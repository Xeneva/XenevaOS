/* Get Xeneva: the msvcrt.dll functions it uses (see ../msvcrt.def) */
#ifndef _GX_STDIO_H
#define _GX_STDIO_H
#include <stddef.h>
#include <stdarg.h>
int _vsnprintf(char*, size_t, const char*, va_list);
#endif
