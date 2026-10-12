#ifndef EMURU_UNISTD_H
#define EMURU_UNISTD_H
#include <stddef.h>
typedef __PTRDIFF_TYPE__ ssize_t;
ssize_t write(int descriptor, const void *buffer, size_t length);
ssize_t read(int descriptor, void *buffer, size_t length);
#endif
