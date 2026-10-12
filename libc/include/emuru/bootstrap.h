#ifndef EMURU_BOOTSTRAP_H
#define EMURU_BOOTSTRAP_H
#include <stdint.h>

#define EMURU_APP_BOOT_MAGIC 0x5041505052554d45ull

typedef struct __attribute__((packed)) emuru_bootstrap {
    uint64_t magic;
    uint64_t console_capability;
    uint64_t stdin_capability;
    uint64_t stdout_capability;
    uint64_t principal;
    uint32_t argument_length;
    uint32_t reserved;
    char argument[128];
} emuru_bootstrap;

const emuru_bootstrap *emuru_bootstrap_info(void);
long emuru_syscall(uint64_t number, uint64_t capability, uint64_t operation,
                   uint64_t rights, const void *buffer, uint64_t length,
                   uint64_t principal);
__attribute__((noreturn)) void emuru_exit(int status);

#endif
