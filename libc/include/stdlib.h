#ifndef EMURU_STDLIB_H
#define EMURU_STDLIB_H
#include <stddef.h>
void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void free(void *pointer);
void *realloc(void *pointer, size_t size);
int atoi(const char *text);
long strtol(const char *restrict text, char **restrict end, int base);
__attribute__((noreturn)) void exit(int status);
__attribute__((noreturn)) void abort(void);
#endif
