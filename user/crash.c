#include <stdint.h>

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

__attribute__((section(".text._start"), noreturn))
void _start(const AppBootstrap *bootstrap) {
    if (!bootstrap || bootstrap->magic != APP_BOOT_MAGIC) {
        for (;;) __asm__ volatile("ud2");
    }
    __asm__ volatile("ud2");
    __builtin_unreachable();
}
