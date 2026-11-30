/* Get Xeneva: the msvcrt.dll functions it uses (see ../msvcrt.def) */
#ifndef _GX_STDLIB_H
#define _GX_STDLIB_H
#include <stddef.h>
void* malloc(size_t);
void* calloc(size_t, size_t);
void* realloc(void*, size_t);
void free(void*);
int abs(int);
long labs(long);
int atoi(const char*);
long strtol(const char*, char**, int);
unsigned long strtoul(const char*, char**, int);
void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
void exit(int);
#endif
