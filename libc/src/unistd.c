#include <emuru/bootstrap.h>
#include <errno.h>
#include <unistd.h>

enum { PIPE_IO = 6, PIPE_WRITE = 2, PIPE_READ = 1, PIPE_WRITE_RIGHT = 2, PIPE_READ_RIGHT = 1, CONSOLE_WRITE = 1, CONSOLE_OPERATION = 1, CONSOLE_RIGHT = 1 };

ssize_t write(int fd, const void *buffer, size_t length) {
    const emuru_bootstrap *b=emuru_bootstrap_info();
    if(!b || !buffer) { errno=EINVAL; return -1; }
    long result;
    if((fd==1 || fd==2) && b->stdout_capability)
        result=emuru_syscall(PIPE_IO,b->stdout_capability,PIPE_WRITE,PIPE_WRITE_RIGHT,buffer,length,b->principal);
    else if(fd==1 || fd==2)
        result=emuru_syscall(CONSOLE_WRITE,b->console_capability,CONSOLE_OPERATION,CONSOLE_RIGHT,buffer,length,b->principal);
    else { errno=EBADF; return -1; }
    if(result<0) { errno=EIO; return -1; } return (ssize_t)result;
}
ssize_t read(int fd, void *buffer, size_t length) {
    const emuru_bootstrap *b=emuru_bootstrap_info();
    if(!b || fd!=0 || !b->stdin_capability || !buffer) { errno=EBADF; return -1; }
    long r=emuru_syscall(PIPE_IO,b->stdin_capability,PIPE_READ,PIPE_READ_RIGHT,buffer,length,b->principal);
    if(r<0){errno=EIO;return -1;} return (ssize_t)r;
}
