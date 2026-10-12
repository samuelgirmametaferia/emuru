#include <stdint.h>
#include <stddef.h>

#define SYSCALL_EXIT 0
#define SYSCALL_CONSOLE_WRITE 1
#define SYSCALL_PIPE_IO 6
#define SYSCALL_SURFACE_CONTROL 9

#define PIPE_WRITE_OPERATION 2
#define PIPE_WRITE_RIGHT (1u << 1)
#define CONSOLE_WRITE_OPERATION 1
#define CONSOLE_WRITE_RIGHT 1
#define GPU_TELEMETRY_OPERATION 6
#define GPU_RIGHT_ADAPTER_QUERY (1u << 0)
#define GPU_TELEMETRY_ACCELERATED_3D (1u << 0)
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
    uint64_t gpu_capability;
    uint64_t filesystem_capability;
    uint64_t input_capability;
    uint64_t cycles_per_us;
    uint32_t display_width;
    uint32_t display_height;
} AppBootstrap;

typedef struct {
    uint16_t version;
    uint16_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_millihz;
    uint32_t reserved;
    uint64_t completed_frames;
    uint64_t last_present_tsc;
    uint64_t interval_cycles;
    uint64_t cycles_per_us;
} GpuFrameTelemetry;

static int64_t system_call(uint64_t number, uint64_t capability, uint64_t operation,
                           uint64_t rights, void *buffer, uint64_t length,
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

static void append_text(char *output, size_t capacity, size_t *length, const char *text) {
    while (*text && *length + 1 < capacity) output[(*length)++] = *text++;
}

static void append_u64(char *output, size_t capacity, size_t *length, uint64_t value) {
    char reversed[24];
    size_t count = 0;
    do {
        reversed[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value && count < sizeof(reversed));
    while (count && *length + 1 < capacity) output[(*length)++] = reversed[--count];
}

static void write_output(const AppBootstrap *bootstrap, const char *output, size_t length) {
    if (bootstrap->stdout_capability) {
        system_call(SYSCALL_PIPE_IO, bootstrap->stdout_capability, PIPE_WRITE_OPERATION,
                    PIPE_WRITE_RIGHT, (void *)output, length, bootstrap->principal);
    } else {
        system_call(SYSCALL_CONSOLE_WRITE, bootstrap->console_capability,
                    CONSOLE_WRITE_OPERATION, CONSOLE_WRITE_RIGHT,
                    (void *)output, length, bootstrap->principal);
    }
}

static __attribute__((noreturn)) void exit_process(uint64_t code) {
    system_call(SYSCALL_EXIT, code, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("ud2");
}

__attribute__((section(".text._start"), noreturn))
void _start(const AppBootstrap *bootstrap) {
    if (!bootstrap || bootstrap->magic != APP_BOOT_MAGIC || !bootstrap->gpu_capability ||
        (!bootstrap->stdout_capability && !bootstrap->console_capability))
        exit_process(64);

    GpuFrameTelemetry telemetry = {0};
    int64_t result = system_call(
        SYSCALL_SURFACE_CONTROL,
        bootstrap->gpu_capability,
        GPU_TELEMETRY_OPERATION,
        GPU_RIGHT_ADAPTER_QUERY,
        &telemetry,
        sizeof(telemetry),
        bootstrap->principal
    );
    if (result < 0 || telemetry.version != 1 ||
        (telemetry.flags & ~GPU_TELEMETRY_ACCELERATED_3D) != 0 ||
        telemetry.reserved != 0)
        exit_process(70);

    uint64_t fps_tenths = 0;
    if (telemetry.interval_cycles && telemetry.cycles_per_us) {
        fps_tenths = telemetry.cycles_per_us * 10000000ull /
                     telemetry.interval_cycles;
    }
    uint64_t refresh_tenths = telemetry.refresh_millihz / 100;
    if (fps_tenths > refresh_tenths) fps_tenths = refresh_tenths;
    char output[192];
    size_t length = 0;
    append_text(output, sizeof(output), &length, "fps: ");
    append_u64(output, sizeof(output), &length, fps_tenths / 10);
    if (length + 1 < sizeof(output)) output[length++] = '.';
    append_u64(output, sizeof(output), &length, fps_tenths % 10);
    append_text(output, sizeof(output), &length, " compositor  |  frames ");
    append_u64(output, sizeof(output), &length, telemetry.completed_frames);
    append_text(output, sizeof(output), &length, "  |  target ");
    append_u64(output, sizeof(output), &length, telemetry.refresh_millihz / 1000);
    append_text(output, sizeof(output), &length, " Hz  |  ");
    append_u64(output, sizeof(output), &length, telemetry.width);
    if (length + 1 < sizeof(output)) output[length++] = 'x';
    append_u64(output, sizeof(output), &length, telemetry.height);
    if (length + 1 < sizeof(output)) output[length++] = '\n';
    write_output(bootstrap, output, length);
    exit_process(0);
}
