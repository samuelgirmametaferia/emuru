#include <stdint.h>
#include <stddef.h>

#define SYSCALL_EXIT 0
#define SYSCALL_CONSOLE_WRITE 1
#define SYSCALL_PIPE_IO 6
#define CONSOLE_OPERATION 1
#define CONSOLE_RIGHT 1
#define PIPE_WRITE_OPERATION 2
#define PIPE_WRITE_RIGHT (1u << 1)
#define APP_BOOT_MAGIC 0x5041505052554d45ull

typedef struct __attribute__((packed)) {
    uint64_t magic;
    uint64_t console_capability;
    uint64_t stdin_capability;
    uint64_t stdout_capability;
    uint64_t principal;
    uint32_t argument_length;
    uint32_t reserved;
    char argument[128];
} AppBootstrap;

static int64_t system_call(uint64_t number, uint64_t capability, uint64_t operation,
                           uint64_t rights, const void *buffer, uint64_t length,
                           uint64_t principal) {
    register uint64_t r10 __asm__("r10") = (uint64_t)buffer;
    register uint64_t r8 __asm__("r8") = length;
    register uint64_t r9 __asm__("r9") = principal;
    register uint64_t rax __asm__("rax") = number;
    __asm__ volatile("syscall"
                     : "+a"(rax)
                     : "D"(capability), "S"(operation), "d"(rights),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return (int64_t)rax;
}

static __attribute__((noreturn)) void exit_process(uint64_t code) {
    system_call(SYSCALL_EXIT, code, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("ud2");
}

__attribute__((section(".text._start"), noreturn))
void _start(const AppBootstrap *bootstrap) {
    if (!bootstrap || bootstrap->magic != APP_BOOT_MAGIC) exit_process(64);
    static const char prefix[] = "hello from /system/bin/hello";
    static const char separator[] = ": ";
    static const char newline[] = "\n";
    system_call(SYSCALL_PIPE_IO, bootstrap->stdout_capability,
                PIPE_WRITE_OPERATION, PIPE_WRITE_RIGHT, prefix, sizeof(prefix) - 1,
                bootstrap->principal);
    if (bootstrap->argument_length) {
        system_call(SYSCALL_PIPE_IO, bootstrap->stdout_capability,
                    PIPE_WRITE_OPERATION, PIPE_WRITE_RIGHT, separator,
                    sizeof(separator) - 1, bootstrap->principal);
        uint32_t length = bootstrap->argument_length;
        if (length > sizeof(bootstrap->argument)) length = sizeof(bootstrap->argument);
        system_call(SYSCALL_PIPE_IO, bootstrap->stdout_capability,
                    PIPE_WRITE_OPERATION, PIPE_WRITE_RIGHT, bootstrap->argument, length,
                    bootstrap->principal);
    }
    system_call(SYSCALL_PIPE_IO, bootstrap->stdout_capability,
                PIPE_WRITE_OPERATION, PIPE_WRITE_RIGHT, newline, 1,
                bootstrap->principal);
    exit_process(0);
}
