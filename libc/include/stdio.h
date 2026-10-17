#ifndef _STDIO_H
#define _STDIO_H
#include <stddef.h>
#include <stdarg.h>
#define EOF (-1)
#define BUFSIZ 4096
#define FILENAME_MAX 256
#define FOPEN_MAX 64
#define L_tmpnam 32
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define _IOFBF 0
#define _IOLBF 1
#define _IONBF 2
typedef struct emuru_file FILE;
typedef long fpos_t;
extern FILE *stdin, *stdout, *stderr;
FILE *fopen(const char *path, const char *mode);
FILE *freopen(const char *path, const char *mode, FILE *stream);
int fclose(FILE *stream);
int fflush(FILE *stream);
size_t fread(void *buffer, size_t size, size_t count, FILE *stream);
size_t fwrite(const void *buffer, size_t size, size_t count, FILE *stream);
int fgetc(FILE *stream); int getc(FILE *stream); int getchar(void);
char *fgets(char *buffer, int size, FILE *stream);
int fputc(int c, FILE *stream); int putc(int c, FILE *stream); int putchar(int c);
int fputs(const char *s, FILE *stream); int puts(const char *s);
int ungetc(int c, FILE *stream);
int fseek(FILE *stream, long offset, int whence);
long ftell(FILE *stream);
void rewind(FILE *stream);
int fgetpos(FILE *stream, fpos_t *pos);
int fsetpos(FILE *stream, const fpos_t *pos);
int feof(FILE *stream); int ferror(FILE *stream); void clearerr(FILE *stream);
int setvbuf(FILE *stream, char *buffer, int mode, size_t size);
void setbuf(FILE *stream, char *buffer);
int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int fprintf(FILE *stream, const char *format, ...) __attribute__((format(printf, 2, 3)));
int sprintf(char *buffer, const char *format, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *buffer, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
int vprintf(const char *format, va_list ap);
int vfprintf(FILE *stream, const char *format, va_list ap);
int vsprintf(char *buffer, const char *format, va_list ap);
int vsnprintf(char *buffer, size_t size, const char *format, va_list ap);
int scanf(const char *format, ...);
int fscanf(FILE *stream, const char *format, ...);
int sscanf(const char *input, const char *format, ...);
int vscanf(const char *format, va_list ap);
int vfscanf(FILE *stream, const char *format, va_list ap);
int vsscanf(const char *input, const char *format, va_list ap);
void perror(const char *message);
int remove(const char *path);
int rename(const char *from, const char *to);
FILE *tmpfile(void);
char *tmpnam(char *buffer);

/* Emuru extensions: streams over objects rather than descriptors. */
FILE *emuru_stream_memory(void *buffer, size_t size, const char *mode);
FILE *emuru_stream_pipe(unsigned long long pipe_token, const char *mode);
char *emuru_format(const char *format, ...) __attribute__((format(printf, 1, 2)));
char *emuru_vformat(const char *format, va_list ap);
long emuru_read_line(char **line, size_t *capacity, FILE *stream);
/* A stream over a descriptor from <fcntl.h> (libc/src/fd.c). */
FILE *fdopen(int fd, const char *mode);
int fileno(FILE *stream);
#endif
