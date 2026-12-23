#ifndef EMURU_BOOTSTRAP_H
#define EMURU_BOOTSTRAP_H
#include <stdint.h>
#include <emuru/syscall.h>

#define EMURU_APP_BOOT_MAGIC 0x3250415552554d45ull
#define EMURU_SHELL_BOOT_MAGIC 0x48534d4552554d45ull
#define EMURU_EXT_BYTES 1536

/* Handed to every spawned application (kernel init::AppBootstrap). `ext`
 * holds the argument string, NUL, then NAME=VALUE entries ending with an
 * empty entry. */
typedef struct __attribute__((packed)) emuru_bootstrap {
    uint64_t magic;
    uint64_t principal;
    uint64_t pid;
    uint64_t parent_pid;
    uint64_t console_capability;
    uint64_t stdin_capability;
    uint64_t stdout_capability;
    uint64_t gpu_capability;
    uint64_t filesystem_capability;
    uint64_t input_capability;
    uint64_t launcher_capability;
    uint64_t ark_capability;
    uint64_t network_capability;
    uint64_t topic_capability;
    uint64_t cycles_per_us;
    uint32_t display_width;
    uint32_t display_height;
    uint32_t ext_length;
    uint32_t reserved;
    char ext[EMURU_EXT_BYTES];
} emuru_bootstrap;

/* Handed to the first (system) process: the desktop. */
typedef struct __attribute__((packed)) emuru_shell_bootstrap {
    uint64_t magic;
    uint64_t console_capability;
    uint64_t display_capability;
    uint64_t input_capability;
    uint64_t ark_capability;
    uint64_t launcher_capability;
    uint64_t root_namespace_capability;
    uint64_t gpu_capability;
    uint64_t waitset_capability;
    uint64_t principal;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t reserved;
    uint64_t network_capability;
    uint64_t topic_capability;
} emuru_shell_bootstrap;

/* Normalised view of whichever bootstrap this process received. */
typedef struct {
    int system;               /* 1 for the first process */
    uint64_t principal;
    uint64_t console;
    uint64_t stdin_pipe;
    uint64_t stdout_pipe;
    uint64_t filesystem;      /* root namespace capability */
    uint64_t launcher;
    uint64_t input;
    uint64_t gpu;
    uint64_t ark;             /* ark broker (request right), or 0 */
    uint64_t network;         /* network stack (connect), or 0 */
    uint64_t topics;          /* topic space (find, open), or 0 */
    uint64_t display;         /* first process only: display lease */
    uint64_t waitset;         /* first process only */
    uint32_t boot_flags;      /* first process only: 1 = boot smoke test */
    uint64_t pid;
    uint32_t display_width, display_height;
    const char *arguments;
} emuru_environment;

const emuru_bootstrap *emuru_bootstrap_info(void);
const emuru_environment *emuru_env(void);
__attribute__((noreturn)) void emuru_exit(int status);

#endif
