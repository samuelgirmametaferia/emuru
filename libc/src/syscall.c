#include <emuru/bootstrap.h>

enum { EMURU_SYSCALL_EXIT = 0 };

long emuru_syscall(uint64_t number, uint64_t capability, uint64_t operation,
                   uint64_t rights, const void *buffer, uint64_t length,
                   uint64_t principal) {
    register uint64_t r10 __asm__("r10") = (uint64_t)buffer;
    register uint64_t r8 __asm__("r8") = length;
    register uint64_t r9 __asm__("r9") = principal;
    register uint64_t rax __asm__("rax") = number;
    __asm__ volatile("syscall" : "+a"(rax)
                     : "D"(capability), "S"(operation), "d"(rights),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return (long)rax;
}

__attribute__((noreturn)) void emuru_exit(int status) {
    emuru_syscall(EMURU_SYSCALL_EXIT, (uint64_t)(unsigned)status, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("ud2");
}

__attribute__((noreturn)) void exit(int status) {
    emuru_exit(status);
}
