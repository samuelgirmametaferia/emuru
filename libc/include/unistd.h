#ifndef _UNISTD_H
#define _UNISTD_H
/* The part of the descriptor API programs and compilers expect, over Emuru
 * file objects (libc/src/fd.c). No fork/exec: Emuru spawns by capability. */
#include <sys/types.h>
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1
ssize_t read(int fd, void *buffer, size_t count);
ssize_t write(int fd, const void *buffer, size_t count);
off_t lseek(int fd, off_t offset, int whence);
int close(int fd);
int unlink(const char *path);
int access(const char *path, int mode);
char *getcwd(char *buffer, size_t size);
int isatty(int fd);
pid_t getpid(void);
unsigned sleep(unsigned seconds);
int usleep(unsigned microseconds);
int chdir(const char *path);
int rmdir(const char *path);
/* Emuru has no exec: programs are spawned with capabilities. Returns -1. */
int execvp(const char *file, char *const argv[]);
#endif
