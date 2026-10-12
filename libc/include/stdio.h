#ifndef EMURU_STDIO_H
#define EMURU_STDIO_H
#include <stdarg.h>
#include <stddef.h>
int putchar(int character);
int puts(const char *text);
int fputs(const char *text, void *stream);
int vprintf(const char *format, va_list arguments);
int printf(const char *format, ...);
#define stdout ((void *)1)
#define stderr ((void *)2)
#endif
